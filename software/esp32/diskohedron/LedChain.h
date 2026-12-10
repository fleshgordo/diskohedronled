/*
LedChain - drives the daisy-chained STP04CM05 boards (4 channels per board).

Replaces the AVR-only ShiftPWM library. Binary Code Modulation, sent by the SPI
peripheral via DMA and sequenced entirely by the hardware:

  - SPI CS drives LE: low while shifting, high = the boards take the new bits.
    CS rises LE_MARGIN clocks after the last clock edge and falls LE_MARGIN clocks before
    the next one, so boards far down the chain latch reliably.
  - one PWM frame = one SCT transfer (segmented transfer) of SEGS segments. The SPI moves
    from one segment to the next on its own, with an LE pulse in between, so the
    timing doesn't depend on the CPU.
  - a bit plane stays visible while the NEXT segment shifts, so that segment is padded with
    leading dummy bytes to the plane's length. The dummy bytes fall off the end of the chain.
  - the big planes (4..7, 16..128 passes) are cut into pieces of 16 passes spread over the
    frame (8 x plane 7, 4 x plane 6, ...). The light then comes in ~2 kHz bursts instead of
    one block per 7.7 ms frame, and a value going from 127 to 128 no longer moves the light
    from one half of the frame to the other, which flickered during slow fades.
  - the last segment latches all outputs off, so the gap between two frames (the only part
    that depends on software) is dark: a late frame dims instead of flashing.
  - holdForFlash() queues many frames as one transfer, which keeps playing while a
    flash write stops the CPU.

Bit order matches the old ShiftPWM setup: the last output is shifted first,
output 0 (board 1, OUT0) last. Per board the outputs are R, B, G, W.
*/
#pragma once

#include <Arduino.h>
#include "driver/spi_master.h"
#include "esp_private/spi_master_internal.h"  // SCT: segmented transfers

#if CONFIG_IDF_TARGET_ESP32C3
#define LEDCHAIN_SPI_HOST SPI2_HOST  // the C3's only free SPI
#else
#define LEDCHAIN_SPI_HOST SPI3_HOST
#endif

class LedChain {
public:
	LedChain(int clkPin, int dataPin, int latchPin, int numTiles, spi_host_device_t host = LEDCHAIN_SPI_HOST);

	bool begin(int spiClockHz);

	// values 0..255 = duty cycle; takes effect on show()
	void set(int tile, uint8_t r, uint8_t g, uint8_t b, uint8_t w);
	// the same with 8 fractional bits (0..65280 = 0..255). The fraction is dithered over
	// 4 frames, which gives slow fades 4x finer steps at the dark end.
	void set16(int tile, uint16_t r, uint16_t g, uint16_t b, uint16_t w);
	void clear();
	void show();

	int numTiles() const { return m_numTiles; }

	// Call before writing to flash. While the flash is written the CPU can't run the SPI
	// interrupt, so the next frame would come late and the lamp flash dark. This queues
	// `ms` worth of the current picture as one hardware transfer and returns once it is playing.
	void holdForFlash(uint32_t ms);

	// diagnostics: late frames (the lamp is dark for the gap). JSON for /api/debug.
	String statsJson();

private:
	static const int CHUNK_BITS = 4;    // big planes are shown in pieces of 2^4 = 16 passes
	static const int SEGS = (1 << (8 - CHUNK_BITS)) - 1 + CHUNK_BITS + 1;  // 15 pieces + planes 3..0 + blank
	static const int LE_MARGIN = 4;     // clocks between the clock edges and LE (1 µs at 4 MHz)
	static const int LE_GAP = 8;        // clocks LE stays high between segments
	static const int MAX_FRAMES = 16;   // longest hold, 123 ms (memory: SEGS x frames descriptors)

	static void task(void *arg);
	static void IRAM_ATTR onDone(spi_transaction_t *t);
	void buildFrame(uint8_t *out, uint32_t frame);
	bool queueFrames(int slot, int set, int frames);

	int m_clkPin, m_dataPin, m_latchPin;
	int m_numTiles;
	int m_numOutputs;  // bits per pass through the chain
	int m_passBytes;
	int8_t m_segPlane[SEGS] = {};  // plane shifted in by each segment, -1 = all off
	int m_segLen[SEGS] = {};       // bytes per segment
	int m_segOff[SEGS] = {};
	size_t m_frameBytes = 0;
	spi_host_device_t m_host;
	spi_device_handle_t m_dev = nullptr;

	uint16_t *m_values;   // written by the effects, 8.8 fixed point
	uint16_t *m_pending;  // handed over to the SPI task on show()
	bool m_dither = false;  // the shown values have fractions: rebuild every frame
	volatile bool m_dirty = true;
	portMUX_TYPE m_mux = portMUX_INITIALIZER_UNLOCKED;

	// two frames: one is being sent while the next one is built in the other
	uint8_t *m_tx[2] = {};

	struct Slot {
		LedChain *self;
		int frames;
		spi_multi_transaction_t seg[SEGS * MAX_FRAMES];
	};
	Slot *m_slots = nullptr;
	int m_maxHoldFrames = MAX_FRAMES;  // 0 = queueing failed, output stopped
	volatile int m_holdFrames = 0;
	SemaphoreHandle_t m_holdStarted = nullptr;

	// filled by onDone() in the SPI interrupt
	uint32_t m_frameUs = 0;  // duration of one frame on the wire
	volatile int64_t m_lastDoneUs = 0;
	volatile uint32_t m_frames = 0, m_late = 0, m_maxGapUs = 0, m_holds = 0;
	volatile int32_t m_lastErr = 0;
	static const int LOG = 16;
	volatile uint32_t m_logAtMs[LOG] = {}, m_logGapUs[LOG] = {};
	volatile uint32_t m_logN = 0;
};
