#include "LedChain.h"
#include <string.h>
#include "esp_timer.h"

LedChain::LedChain(int clkPin, int dataPin, int latchPin, int numTiles, spi_host_device_t host)
	: m_clkPin(clkPin), m_dataPin(dataPin), m_latchPin(latchPin), m_numTiles(numTiles), m_host(host) {
	m_numOutputs = numTiles * 4;
	m_passBytes = (m_numOutputs + 7) / 8;
	m_values = (uint16_t *)calloc(m_numOutputs, 2);
	m_pending = (uint16_t *)calloc(m_numOutputs, 2);
}

void LedChain::set(int tile, uint8_t r, uint8_t g, uint8_t b, uint8_t w) {
	set16(tile, r << 8, g << 8, b << 8, w << 8);
}

void LedChain::set16(int tile, uint16_t r, uint16_t g, uint16_t b, uint16_t w) {
	if (tile < 0 || tile >= m_numTiles) return;
	uint16_t *v = m_values + tile * 4;
	v[0] = r;
	v[1] = b;
	v[2] = g;
	v[3] = w;
}

void LedChain::clear() {
	memset(m_values, 0, m_numOutputs * 2);
}

void LedChain::show() {
	portENTER_CRITICAL(&m_mux);
	memcpy(m_pending, m_values, m_numOutputs * 2);
	m_dirty = true;
	portEXIT_CRITICAL(&m_mux);
}

bool LedChain::begin(int spiClockHz) {
	// What a frame shows, in order: 15 pieces of 16 passes (plane 7 in every second one,
	// plane 6 in every fourth, ... = number of trailing 1 bits), then planes 3, 2, 1, 0 and
	// all off. 8x16 + 4x16 + 2x16 + 16 + 8 + 4 + 2 + 1 + 1 = 256 passes.
	const int chunk = 1 << CHUNK_BITS, pieces = (1 << (8 - CHUNK_BITS)) - 1;
	int8_t plane[SEGS];
	int shown[SEGS];  // passes
	for (int s = 0; s < pieces; s++) {
		int ones = 0;
		while (s >> ones & 1) ones++;
		plane[s] = 7 - ones;
		shown[s] = chunk;
	}
	for (int k = CHUNK_BITS - 1, s = pieces; k >= -1; k--, s++) {
		plane[s] = k;  // -1 = blank, last
		shown[s] = k < 0 ? 1 : 1 << k;
	}

	// Segment j shifts in plane[j] and meanwhile shows what segment j-1 latched (segment 0:
	// the blank of the previous frame), so its length is shown[j-1] passes. The LE pulse
	// between segments adds a fixed time; it is taken off the padding where there is padding,
	// so the planes keep their 1:2:4:... ratio.
	const int overheadBytes = (2 * LE_MARGIN + LE_GAP) / 8;
	size_t off = 0;
	for (int k = 0; k < SEGS; k++) {
		m_segPlane[k] = plane[k];
		int passes = shown[(k + SEGS - 1) % SEGS];
		int len = passes * m_passBytes;
		if (passes > 1) len -= overheadBytes;
		m_segLen[k] = len;
		m_segOff[k] = off;
		off += (len + 3) & ~3;  // keep every segment word-aligned for DMA
	}
	m_frameBytes = off;
	for (int s = 0; s < 2; s++) {
		m_tx[s] = (uint8_t *)heap_caps_calloc(1, m_frameBytes, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
		if (!m_tx[s]) {
			Serial.println("LedChain: out of DMA memory");
			return false;
		}
	}

	spi_bus_config_t bus = {};
	bus.mosi_io_num = m_dataPin;
	bus.miso_io_num = -1;
	bus.sclk_io_num = m_clkPin;
	bus.quadwp_io_num = -1;
	bus.quadhd_io_num = -1;
	// max_transfer_sz sets the size of the DMA descriptor pool. SCT needs 2 per segment (config +
	// data, every segment is < 4092 bytes), for a hold plus the frame queued behind it. Running out
	// must never happen: IDF 5.5 then leaks the descriptors and memory of the failed transfer.
	bus.max_transfer_sz = (SEGS * 2 * (MAX_FRAMES + 1) + 8) * 4092;
	esp_err_t err = spi_bus_initialize(m_host, &bus, SPI_DMA_CH_AUTO);
	if (err != ESP_OK) {
		Serial.printf("LedChain: spi_bus_initialize: %s\n", esp_err_to_name(err));
		return false;
	}

	spi_device_interface_config_t dev = {};
	dev.mode = 3;  // CPOL=1, CPHA=1 like the old ShiftPWM
	dev.clock_speed_hz = spiClockHz;
	dev.spics_io_num = m_latchPin;  // CS = LE
	dev.cs_ena_pretrans = LE_MARGIN;
	dev.cs_ena_posttrans = LE_MARGIN;
	dev.flags = SPI_DEVICE_HALFDUPLEX;
	dev.queue_size = 2;
	dev.post_cb = onDone;
	err = spi_bus_add_device(m_host, &dev, &m_dev);
	if (err != ESP_OK) {
		Serial.printf("LedChain: spi_bus_add_device: %s\n", esp_err_to_name(err));
		return false;
	}
	m_slots = (Slot *)heap_caps_calloc(2, sizeof(Slot), MALLOC_CAP_INTERNAL);
	m_holdStarted = xSemaphoreCreateBinary();
	err = m_slots ? spi_bus_multi_trans_mode_enable(m_dev, true) : ESP_ERR_NO_MEM;
	if (err != ESP_OK) {
		Serial.printf("LedChain: SCT mode: %s\n", esp_err_to_name(err));
		return false;
	}
	uint32_t clocks = m_frameBytes * 8 + SEGS * (2 * LE_MARGIN + LE_GAP);
	m_frameUs = (uint32_t)((uint64_t)clocks * 1000000 / spiClockHz);
	Serial.printf("LedChain: CLK %d, DATA %d, LE %d, %d Hz, %u bytes/frame, %d segments\n", m_clkPin,
	              m_dataPin, m_latchPin, spiClockHz, (unsigned)m_frameBytes, SEGS);

	// core 0 next to WiFi; the task sleeps while DMA runs
	xTaskCreatePinnedToCore(task, "ledchain", 4096, this, configMAX_PRIORITIES - 1, nullptr, 0);
	return true;
}

void LedChain::buildFrame(uint8_t *out, uint32_t frame) {
	const int N = m_numOutputs, R = m_passBytes;
	uint16_t v[N];
	portENTER_CRITICAL(&m_mux);
	memcpy(v, m_pending, N * 2);
	m_dirty = false;
	portEXIT_CRITICAL(&m_mux);

	// ordered dither over 4 frames: fraction 1/4 -> +1 in one frame of four, 1/2 in two, ...
	// Each output starts at another phase, so neighbouring LEDs don't step together.
	static const uint8_t THRESHOLD[4] = {32, 160, 96, 224};
	uint8_t duty[N];
	bool frac = false;
	for (int i = 0; i < N; i++) {
		int d = v[i] >> 8;
		uint8_t f = v[i] & 0xff;
		if (f) {
			frac = true;
			if (d < 255 && f > THRESHOLD[(frame + i) & 3]) d++;
		}
		duty[i] = d;
	}
	m_dither = frac;

	uint8_t pat[8][R];
	memset(pat, 0, sizeof(pat));
	const int pad = R * 8 - N;  // so that output 0 is the very last bit of a pass
	for (int k = 0; k < 8; k++) {
		for (int i = 0; i < N; i++) {
			int s = pad + i;  // stream position of output N-1-i
			if (duty[N - 1 - i] & (1 << k)) pat[k][s >> 3] |= 0x80 >> (s & 7);
		}
	}
	memset(out, 0, m_frameBytes);  // padding and the blank segment stay 0
	for (int j = 0; j < SEGS; j++)  // the pattern is the tail of the segment
		if (m_segPlane[j] >= 0) memcpy(out + m_segOff[j] + m_segLen[j] - R, pat[m_segPlane[j]], R);
}

// SPI interrupt, once per transfer. Transfers normally finish exactly frames x m_frameUs
// apart; more means the SPI sat idle (lamp dark) because the interrupt or the task came late.
void IRAM_ATTR LedChain::onDone(spi_transaction_t *t) {
	Slot *slot = (Slot *)t->user;
	LedChain *self = slot->self;
	int64_t now = esp_timer_get_time();
	if (self->m_lastDoneUs) {
		int64_t gap = now - self->m_lastDoneUs - (int64_t)slot->frames * self->m_frameUs;
		if (gap > 500) {
			self->m_late++;
			if (gap > self->m_maxGapUs) self->m_maxGapUs = gap;
			uint32_t i = self->m_logN++ % LOG;
			self->m_logAtMs[i] = now / 1000;
			self->m_logGapUs[i] = gap;
		}
	}
	self->m_lastDoneUs = now;
	self->m_frames += slot->frames;
}

String LedChain::statsJson() {
	String s = "{\"frameUs\":" + String(m_frameUs) + ",\"frames\":" + String(m_frames) +
	           ",\"late\":" + String(m_late) + ",\"holds\":" + String(m_holds) +
	           ",\"maxHoldFrames\":" + String(m_maxHoldFrames) + ",\"lastErr\":" + String(m_lastErr) +
	           ",\"maxGapUs\":" + String(m_maxGapUs) + ",\"recent\":[";
	uint32_t n = m_logN, first = n > LOG ? n - LOG : 0;
	for (uint32_t k = first; k < n; k++) {
		if (k > first) s += ",";
		s += "[" + String(m_logAtMs[k % LOG]) + "," + String(m_logGapUs[k % LOG]) + "]";
	}
	return s + "]}";
}

void LedChain::holdForFlash(uint32_t ms) {
	if (!m_holdStarted) return;
	int frames = ms * 1000 / m_frameUs + 1;
	m_holdFrames = frames > MAX_FRAMES ? MAX_FRAMES : frames;
	xSemaphoreTake(m_holdStarted, pdMS_TO_TICKS(60));  // at most ~2 frames
}

bool LedChain::queueFrames(int slotIdx, int set, int frames) {
	Slot &sl = m_slots[slotIdx];
	sl.self = this;
	sl.frames = frames;
	for (int f = 0, n = 0; f < frames; f++) {
		for (int k = 0; k < SEGS; k++, n++) {
			spi_multi_transaction_t &s = sl.seg[n];
			s = {};
			s.base.length = m_segLen[k] * 8;
			s.base.tx_buffer = m_tx[set] + m_segOff[k];
			s.base.user = &sl;
			s.sct_gap_len = LE_GAP;
		}
	}
	esp_err_t err = spi_device_queue_multi_trans(m_dev, sl.seg, frames * SEGS, portMAX_DELAY);
	if (err != ESP_OK) m_lastErr = err;
	return err == ESP_OK;
}

void LedChain::task(void *arg) {
	LedChain *self = (LedChain *)arg;
	spi_multi_transaction_t *done;
	int set = 0;  // buffer of the newest queued frame
	bool holdQueued = false;

	// The SPI must never run dry: transfer n+1 is queued before waiting for transfer n.
	for (uint32_t n = 0;; n++) {
		if (self->m_dirty || self->m_dither) {
			// the other buffer belonged to the transfer that has just finished
			set ^= 1;
			self->buildFrame(self->m_tx[set], n);
		}
		int frames = holdQueued ? 1 : self->m_holdFrames;
		if (frames > self->m_maxHoldFrames) frames = self->m_maxHoldFrames;
		if (frames < 1) frames = 1;
		if (!self->queueFrames(n & 1, set, frames)) {
			// shouldn't happen (descriptor pool sized above). Retrying would leak memory: stop.
			Serial.printf("LedChain: queueing failed (%d), LED output stopped\n", (int)self->m_lastErr);
			self->m_maxHoldFrames = 0;
			vTaskDelete(nullptr);
		}
		if (frames > 1) holdQueued = true;
		if (!n) continue;
		spi_device_get_multi_trans_result(self->m_dev, &done, portMAX_DELAY);
		if (holdQueued && frames > 1) {  // the transfer before the hold ended: it is playing now
			self->m_holdFrames = 0;
			self->m_holds++;
			xSemaphoreGive(self->m_holdStarted);
		} else if (holdQueued) {
			holdQueued = false;  // the hold itself has finished
		}
	}
}
