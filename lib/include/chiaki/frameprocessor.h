// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL

#ifndef CHIAKI_FRAMEPROCESSOR_H
#define CHIAKI_FRAMEPROCESSOR_H

#include "common.h"
#include "takion.h"
#include "packetstats.h"

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct chiaki_stream_stats_t
{
	uint64_t frames;
	uint64_t bytes;
} ChiakiStreamStats;

CHIAKI_EXPORT void chiaki_stream_stats_reset(ChiakiStreamStats *stats);
CHIAKI_EXPORT void chiaki_stream_stats_frame(ChiakiStreamStats *stats, uint64_t size);
CHIAKI_EXPORT uint64_t chiaki_stream_stats_bitrate(ChiakiStreamStats *stats, uint64_t framerate);

struct chiaki_frame_unit_t;
typedef struct chiaki_frame_unit_t ChiakiFrameUnit;

typedef struct chiaki_frame_processor_t
{
	ChiakiLog *log;
	uint8_t *frame_buf;
	size_t frame_buf_size;
	size_t buf_size_per_unit;
	size_t buf_stride_per_unit;
	unsigned int units_source_expected;
	unsigned int units_fec_expected;
	unsigned int units_source_received;
	unsigned int units_fec_received;
	ChiakiFrameUnit *unit_slots;
	size_t unit_slots_size;
	size_t unit_slots_capacity;
	bool flushed; // whether we have already flushed the current frame, i.e. are only interested in stats, not data.
	// Whether the current frame was delivered by flush (complete, or
	// recovered by FEC). Packet stats use this to discount wire loss that
	// FEC already absorbed; reset on every alloc_frame.
	bool frame_delivered;
	ChiakiStreamStats stream_stats;
} ChiakiFrameProcessor;

typedef enum chiaki_frame_flush_result_t {
	CHIAKI_FRAME_PROCESSOR_FLUSH_RESULT_SUCCESS = 0,
	CHIAKI_FRAME_PROCESSOR_FLUSH_RESULT_FEC_SUCCESS = 1,
	CHIAKI_FRAME_PROCESSOR_FLUSH_RESULT_FEC_FAILED = 2,
	CHIAKI_FRAME_PROCESSOR_FLUSH_RESULT_FAILED = 3
} ChiakiFrameProcessorFlushResult;

CHIAKI_EXPORT void chiaki_frame_processor_init(ChiakiFrameProcessor *frame_processor, ChiakiLog *log);
CHIAKI_EXPORT void chiaki_frame_processor_fini(ChiakiFrameProcessor *frame_processor);

CHIAKI_EXPORT void chiaki_frame_processor_report_packet_stats(ChiakiFrameProcessor *frame_processor, ChiakiPacketStats *packet_stats);
CHIAKI_EXPORT ChiakiErrorCode chiaki_frame_processor_alloc_frame(ChiakiFrameProcessor *frame_processor, ChiakiTakionAVPacket *packet);
CHIAKI_EXPORT ChiakiErrorCode chiaki_frame_processor_put_unit(ChiakiFrameProcessor *frame_processor, ChiakiTakionAVPacket *packet);

/**
 * @param frame unless CHIAKI_FRAME_PROCESSOR_FLUSH_RESULT_FAILED returned, will receive a pointer into the internal buffer of frame_processor.
 * MUST NOT be used after the next call to this frame processor!
 */
CHIAKI_EXPORT ChiakiFrameProcessorFlushResult chiaki_frame_processor_flush(ChiakiFrameProcessor *frame_processor, uint8_t **frame, size_t *frame_size);

/**
 * Peek at the payload of the first source unit of the frame currently
 * being built, without running FEC or assembling the frame. The payload
 * starts at the frame's first byte (the unit's 2-byte padding prefix is
 * skipped), so it can be inspected e.g. for the slice type before
 * deciding whether FEC is worth running at all.
 *
 * @return true when unit 0 has been received; false when it is missing
 * (FEC would be needed to recover it) or no frame is being built. The
 * returned pointer is into the internal buffer and must not be used
 * after the next call to this frame processor.
 */
CHIAKI_EXPORT bool chiaki_frame_processor_peek_first_unit(ChiakiFrameProcessor *frame_processor, uint8_t **data, size_t *size);

/**
 * Discard the frame currently being built without running FEC or
 * assembling it, for frames that are known to be dropped anyway (e.g.
 * P-frames received while waiting for an IDR frame). Packet statistics
 * still see the units received so far, the frame counts as not
 * delivered, and stream statistics account the received source bytes.
 * Late units of the discarded frame are still counted for statistics
 * but their data is ignored.
 */
CHIAKI_EXPORT void chiaki_frame_processor_discard_frame(ChiakiFrameProcessor *frame_processor);

static inline bool chiaki_frame_processor_flush_possible(ChiakiFrameProcessor *frame_processor)
{
	return frame_processor->units_source_received + frame_processor->units_fec_received
		>= frame_processor->units_source_expected;
}

#ifdef __cplusplus
}
#endif

#endif // CHIAKI_FRAMEPROCESSOR_H
