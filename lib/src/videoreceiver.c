// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL

#include <chiaki/videoreceiver.h>
#include <chiaki/time.h>
#include "../include/chiaki/session.h"

#include <string.h>

// While waiting for a requested IDR frame, request it again in case the request
// or the IDR frame itself was lost; otherwise the picture would stay frozen.
// The first retry comes quickly (a lost request should not cost a full second
// of frozen picture), then the interval backs off so repeated IDR requests do
// not flood the stream with keyframes. The cap keeps retries at least as
// frequent as the previous fixed 1000 ms interval.
#define VIDEO_IDR_RETRY_INTERVAL_INITIAL_MS 350
#define VIDEO_IDR_RETRY_INTERVAL_MAX_MS 1000

// Two-stage IDR on FEC failure: a single isolated FEC failure does not freeze
// the picture waiting for an IDR. The next frames first get their chance to
// recover by rewriting their reference frame to an older available one. The
// IDR request is escalated only when that recovery fails or when a second
// FEC failure lands within this window of the previous one.
#define VIDEO_FEC_FAILURE_IDR_WINDOW_MS 500

static ChiakiErrorCode chiaki_video_receiver_flush_frame(ChiakiVideoReceiver *video_receiver);

static void add_ref_frame(ChiakiVideoReceiver *video_receiver, int32_t frame)
{
	if(video_receiver->reference_frames[0] != -1)
	{
		memmove(&video_receiver->reference_frames[1], &video_receiver->reference_frames[0], sizeof(int32_t) * 15);
		video_receiver->reference_frames[0] = frame;
		return;
	}
	for(int i=15; i>=0; i--)
	{
		if(video_receiver->reference_frames[i] == -1)
		{
			video_receiver->reference_frames[i] = frame;
			return;
		}
	}
}

static bool have_ref_frame(ChiakiVideoReceiver *video_receiver, int32_t frame)
{
	for(int i=0; i<16; i++)
		if(video_receiver->reference_frames[i] == frame)
			return true;
	return false;
}

CHIAKI_EXPORT void chiaki_video_receiver_init(ChiakiVideoReceiver *video_receiver, struct chiaki_session_t *session, ChiakiPacketStats *packet_stats)
{
	video_receiver->session = session;
	video_receiver->log = session->log;
	memset(video_receiver->profiles, 0, sizeof(video_receiver->profiles));
	video_receiver->profiles_count = 0;
	video_receiver->profile_cur = -1;

	video_receiver->frame_index_cur = -1;
	video_receiver->frame_index_prev = -1;
	video_receiver->frame_index_prev_complete = 0;

	chiaki_frame_processor_init(&video_receiver->frame_processor, video_receiver->log);
	video_receiver->packet_stats = packet_stats;

	video_receiver->frames_lost = 0;
	video_receiver->frames_lost_total = 0;
	memset(video_receiver->reference_frames, -1, sizeof(video_receiver->reference_frames));
	chiaki_bitstream_init(&video_receiver->bitstream, video_receiver->log, video_receiver->session->connect_info.video_profile.codec);
	chiaki_mutex_init(&video_receiver->waiting_for_idr_mutex, false);
	video_receiver->waiting_for_idr = false;
	video_receiver->idr_request_last_ms = 0;
	video_receiver->idr_retry_interval_ms = VIDEO_IDR_RETRY_INTERVAL_INITIAL_MS;
	video_receiver->fec_failure_last_ms = 0;
	video_receiver->fec_failure_window_active = false;
	video_receiver->old_packet_log_last_ms = 0;
	video_receiver->old_packet_log_suppressed = 0;
	video_receiver->fec_waiting_log_last_ms = 0;
	video_receiver->fec_waiting_log_suppressed = 0;
	chiaki_mutex_init(&video_receiver->frames_lost_mutex, false);
}

CHIAKI_EXPORT void chiaki_video_receiver_fini(ChiakiVideoReceiver *video_receiver)
{
	for(size_t i=0; i<video_receiver->profiles_count; i++)
		free(video_receiver->profiles[i].header);
	chiaki_mutex_fini(&video_receiver->waiting_for_idr_mutex);
	chiaki_mutex_fini(&video_receiver->frames_lost_mutex);
	chiaki_frame_processor_fini(&video_receiver->frame_processor);
}

CHIAKI_EXPORT void chiaki_video_receiver_set_waiting_for_idr(ChiakiVideoReceiver *video_receiver, bool waiting_for_idr)
{
	chiaki_mutex_lock(&video_receiver->waiting_for_idr_mutex);
	video_receiver->waiting_for_idr = waiting_for_idr;
	if(waiting_for_idr)
	{
		video_receiver->idr_request_last_ms = chiaki_time_now_monotonic_ms();
		video_receiver->idr_retry_interval_ms = VIDEO_IDR_RETRY_INTERVAL_INITIAL_MS;
	}
	chiaki_mutex_unlock(&video_receiver->waiting_for_idr_mutex);
}

/**
 * While waiting for an IDR frame, request it again once the current retry
 * interval has passed since it was last requested. The interval starts at
 * VIDEO_IDR_RETRY_INTERVAL_INITIAL_MS and doubles per retry up to
 * VIDEO_IDR_RETRY_INTERVAL_MAX_MS.
 */
static void video_receiver_retry_idr_request(ChiakiVideoReceiver *video_receiver)
{
	chiaki_mutex_lock(&video_receiver->waiting_for_idr_mutex);
	uint64_t now_ms = chiaki_time_now_monotonic_ms();
	bool due = video_receiver->waiting_for_idr
		&& now_ms - video_receiver->idr_request_last_ms >= video_receiver->idr_retry_interval_ms;
	if(due)
	{
		video_receiver->idr_request_last_ms = now_ms;
		video_receiver->idr_retry_interval_ms *= 2;
		if(video_receiver->idr_retry_interval_ms > VIDEO_IDR_RETRY_INTERVAL_MAX_MS)
			video_receiver->idr_retry_interval_ms = VIDEO_IDR_RETRY_INTERVAL_MAX_MS;
	}
	chiaki_mutex_unlock(&video_receiver->waiting_for_idr_mutex);
	if(!due)
		return;

	ChiakiErrorCode err = stream_connection_send_idr_request(&video_receiver->session->stream_connection);
	if(err == CHIAKI_ERR_SUCCESS)
		CHIAKI_LOGI(video_receiver->log, "Still waiting for IDR frame, requested it again");
	else
		CHIAKI_LOGW(video_receiver->log, "Still waiting for IDR frame and the request could not be sent again: %s", chiaki_error_string(err));
}

/**
 * Note an FEC failure for the two-stage IDR escalation.
 *
 * @return true when this is the second FEC failure within
 * VIDEO_FEC_FAILURE_IDR_WINDOW_MS of the previous one, i.e. the IDR
 * request should be escalated now. A first, isolated failure returns
 * false: the following frames may still recover by reference rewriting.
 */
static bool video_receiver_note_fec_failure(ChiakiVideoReceiver *video_receiver)
{
	uint64_t now_ms = chiaki_time_now_monotonic_ms();
	chiaki_mutex_lock(&video_receiver->waiting_for_idr_mutex);
	bool escalate = video_receiver->fec_failure_window_active
		&& now_ms - video_receiver->fec_failure_last_ms < VIDEO_FEC_FAILURE_IDR_WINDOW_MS;
	video_receiver->fec_failure_last_ms = now_ms;
	video_receiver->fec_failure_window_active = true;
	chiaki_mutex_unlock(&video_receiver->waiting_for_idr_mutex);
	return escalate;
}

static void video_receiver_reset_fec_failure_window(ChiakiVideoReceiver *video_receiver)
{
	chiaki_mutex_lock(&video_receiver->waiting_for_idr_mutex);
	video_receiver->fec_failure_window_active = false;
	chiaki_mutex_unlock(&video_receiver->waiting_for_idr_mutex);
}

/**
 * Escalate to an IDR request (stage two): send the request and enter the
 * waiting state, or retry the request when already waiting.
 *
 * @return true when an IDR request is in flight (sent now or already
 * being waited for), false when the request could not be sent.
 */
static bool video_receiver_escalate_idr_request(ChiakiVideoReceiver *video_receiver, const char *reason)
{
	if(chiaki_video_receiver_get_waiting_for_idr(video_receiver))
	{
		video_receiver_retry_idr_request(video_receiver);
		return true;
	}

	ChiakiErrorCode err = stream_connection_send_idr_request(&video_receiver->session->stream_connection);
	if(err != CHIAKI_ERR_SUCCESS)
	{
		CHIAKI_LOGW(video_receiver->log, "IDR request (%s) could not be sent: %s", reason, chiaki_error_string(err));
		return false;
	}
	chiaki_video_receiver_set_waiting_for_idr(video_receiver, true);
	CHIAKI_LOGI(video_receiver->log, "Requested IDR frame (%s), waiting for IDR frame", reason);
	return true;
}

CHIAKI_EXPORT bool chiaki_video_receiver_get_waiting_for_idr(ChiakiVideoReceiver *video_receiver)
{
	bool waiting_for_idr;
	chiaki_mutex_lock(&video_receiver->waiting_for_idr_mutex);
	waiting_for_idr = video_receiver->waiting_for_idr;
	chiaki_mutex_unlock(&video_receiver->waiting_for_idr_mutex);
	return waiting_for_idr;
}

CHIAKI_EXPORT int32_t chiaki_video_receiver_get_frames_lost_total(ChiakiVideoReceiver *video_receiver)
{
	int32_t total;
	chiaki_mutex_lock(&video_receiver->frames_lost_mutex);
	total = video_receiver->frames_lost_total;
	chiaki_mutex_unlock(&video_receiver->frames_lost_mutex);
	return total;
}

CHIAKI_EXPORT void chiaki_video_receiver_stream_info(ChiakiVideoReceiver *video_receiver, ChiakiVideoProfile *profiles, size_t profiles_count)
{
	if(video_receiver->profiles_count > 0)
	{
		CHIAKI_LOGE(video_receiver->log, "Video Receiver profiles already set");
		return;
	}

	memcpy(video_receiver->profiles, profiles, profiles_count * sizeof(ChiakiVideoProfile));
	video_receiver->profiles_count = profiles_count;

	CHIAKI_LOGI(video_receiver->log, "Video Profiles:");
	for(size_t i=0; i<video_receiver->profiles_count; i++)
	{
		ChiakiVideoProfile *profile = &video_receiver->profiles[i];
		CHIAKI_LOGI(video_receiver->log, "  %zu: %ux%u", i, profile->width, profile->height);
		//chiaki_log_hexdump(video_receiver->log, CHIAKI_LOG_DEBUG, profile->header, profile->header_sz);
	}
}

// Returns true when the log line should be suppressed (at most one per second).
static bool video_receiver_log_throttled(uint64_t *last_ms, unsigned int *suppressed)
{
	const uint64_t now_ms = chiaki_time_now_monotonic_ms();
	if(now_ms - *last_ms < 1000)
	{
		(*suppressed)++;
		return true;
	}
	*last_ms = now_ms;
	return false;
}

CHIAKI_EXPORT void chiaki_video_receiver_av_packet(ChiakiVideoReceiver *video_receiver, ChiakiTakionAVPacket *packet)
{
	// old frame?
	ChiakiSeqNum16 frame_index = packet->frame_index;
	ChiakiErrorCode err = CHIAKI_ERR_SUCCESS;
	if(video_receiver->frame_index_cur >= 0
		&& chiaki_seq_num_16_lt(frame_index, (ChiakiSeqNum16)video_receiver->frame_index_cur))
	{
		if(!video_receiver_log_throttled(&video_receiver->old_packet_log_last_ms, &video_receiver->old_packet_log_suppressed))
		{
			CHIAKI_LOGW(video_receiver->log, "Video Receiver received old frame packet (%u suppressed)", video_receiver->old_packet_log_suppressed);
			video_receiver->old_packet_log_suppressed = 0;
		}
		return;
	}

	// check adaptive stream index
	if(video_receiver->profile_cur < 0 || video_receiver->profile_cur != packet->adaptive_stream_index)
	{
		if(packet->adaptive_stream_index >= video_receiver->profiles_count)
		{
			CHIAKI_LOGE(video_receiver->log, "Packet has invalid adaptive stream index %u >= %u",
					(unsigned int)packet->adaptive_stream_index,
					(unsigned int)video_receiver->profiles_count);
			return;
		}
		video_receiver->profile_cur = packet->adaptive_stream_index;

		ChiakiVideoProfile *profile = video_receiver->profiles + video_receiver->profile_cur;
		CHIAKI_LOGI(video_receiver->log, "Switched to profile %d, resolution: %ux%u", video_receiver->profile_cur, profile->width, profile->height);
		if(video_receiver->session->video_sample_cb)
			video_receiver->session->video_sample_cb(profile->header, profile->header_sz, 0, false, video_receiver->session->video_sample_cb_user);
		if(!chiaki_bitstream_header(&video_receiver->bitstream, profile->header, profile->header_sz))
			CHIAKI_LOGW(video_receiver->log, "Failed to parse video header");
	}

	// next frame?
	if(video_receiver->frame_index_cur < 0 ||
		chiaki_seq_num_16_gt(frame_index, (ChiakiSeqNum16)video_receiver->frame_index_cur))
	{
		// last frame not flushed yet? Flush first so the packet stats below
		// know whether FEC recovered the frame before reporting its loss.
		if(video_receiver->frame_index_cur >= 0 && video_receiver->frame_index_prev != video_receiver->frame_index_cur)
			err = chiaki_video_receiver_flush_frame(video_receiver);

		if(err != CHIAKI_ERR_SUCCESS)
			CHIAKI_LOGW(video_receiver->log, "Video receiver could not flush frame.");

		if(video_receiver->packet_stats)
			chiaki_frame_processor_report_packet_stats(&video_receiver->frame_processor, video_receiver->packet_stats);

		ChiakiSeqNum16 next_frame_expected = (ChiakiSeqNum16)(video_receiver->frame_index_prev_complete + 1);
		if(chiaki_seq_num_16_gt(frame_index, next_frame_expected)
			&& !(frame_index == 1 && video_receiver->frame_index_cur < 0)) // ok for frame 1
		{
			CHIAKI_LOGW(video_receiver->log, "Detected missing or corrupt frame(s) from %d to %d", next_frame_expected, (int)frame_index);
			err = stream_connection_send_corrupt_frame(&video_receiver->session->stream_connection, next_frame_expected, frame_index - 1);
			if(err != CHIAKI_ERR_SUCCESS)
				CHIAKI_LOGW(video_receiver->log, "Error sending corrupt frame.");
		}

		video_receiver->frame_index_cur = frame_index;
		err = chiaki_frame_processor_alloc_frame(&video_receiver->frame_processor, packet);
		if(err != CHIAKI_ERR_SUCCESS)
			CHIAKI_LOGW(video_receiver->log, "Video receiver could not allocate frame for packet.");
	}

	err = chiaki_frame_processor_put_unit(&video_receiver->frame_processor, packet);
	if(err != CHIAKI_ERR_SUCCESS)
		CHIAKI_LOGW(video_receiver->log, "Video receiver could not put unit.");

	// if we are currently building up a frame
	if(video_receiver->frame_index_cur != video_receiver->frame_index_prev)
	{
		// if we already have enough for the whole frame, flush it already
		if(chiaki_frame_processor_flush_possible(&video_receiver->frame_processor) || packet->unit_index == packet->units_in_frame_total - 1)
			err = chiaki_video_receiver_flush_frame(video_receiver);
		if(err != CHIAKI_ERR_SUCCESS)
			CHIAKI_LOGW(video_receiver->log, "Video receiver could not flush frame.");
	}
}

static ChiakiErrorCode chiaki_video_receiver_flush_frame(ChiakiVideoReceiver *video_receiver)
{
	// While waiting for an IDR frame, a P-frame will be discarded below
	// anyway. When the first unit is already here and positively peeks as
	// a P slice, skip the FEC decode (and frame assembly) entirely and
	// discard the frame right away. Any doubt (unit 0 missing, peek
	// fails, slice type is not P) falls through to the normal flush, so
	// the awaited IDR frame itself always gets its full FEC treatment.
	if(chiaki_video_receiver_get_waiting_for_idr(video_receiver))
	{
		uint8_t *peek_data;
		size_t peek_size;
		ChiakiBitstreamSliceType peek_slice_type;
		if(chiaki_frame_processor_peek_first_unit(&video_receiver->frame_processor, &peek_data, &peek_size)
			&& peek_size >= 16
			&& chiaki_bitstream_slice_type_peek(&video_receiver->bitstream, peek_data, (unsigned)peek_size, &peek_slice_type)
			&& peek_slice_type == CHIAKI_BITSTREAM_SLICE_P)
		{
			CHIAKI_LOGV(video_receiver->log, "Skipping P-frame %d while waiting for IDR (FEC skipped)", (int)video_receiver->frame_index_cur);
			chiaki_frame_processor_discard_frame(&video_receiver->frame_processor);
			video_receiver_retry_idr_request(video_receiver);
			video_receiver->frame_index_prev = video_receiver->frame_index_cur;
			return CHIAKI_ERR_SUCCESS;
		}
	}

	uint8_t *frame;
	size_t frame_size;
	ChiakiFrameProcessorFlushResult flush_result = chiaki_frame_processor_flush(&video_receiver->frame_processor, &frame, &frame_size);

	if(flush_result == CHIAKI_FRAME_PROCESSOR_FLUSH_RESULT_FAILED
		|| flush_result == CHIAKI_FRAME_PROCESSOR_FLUSH_RESULT_FEC_FAILED)
	{
		if (flush_result == CHIAKI_FRAME_PROCESSOR_FLUSH_RESULT_FEC_FAILED)
		{
			ChiakiSeqNum16 next_frame_expected = (ChiakiSeqNum16)(video_receiver->frame_index_prev_complete + 1);
			stream_connection_send_corrupt_frame(&video_receiver->session->stream_connection, next_frame_expected, video_receiver->frame_index_cur);
			if(video_receiver->session->connect_info.enable_idr_on_fec_failure)
			{
				bool waiting_for_idr = chiaki_video_receiver_get_waiting_for_idr(video_receiver);
				bool idr_request_sent = waiting_for_idr;
				bool idr_deferred = false;
				if(waiting_for_idr)
				{
					if(!video_receiver_log_throttled(&video_receiver->fec_waiting_log_last_ms, &video_receiver->fec_waiting_log_suppressed))
					{
						CHIAKI_LOGW(video_receiver->log, "Video FEC failure, already waiting for requested IDR (%u suppressed)", video_receiver->fec_waiting_log_suppressed);
						video_receiver->fec_waiting_log_suppressed = 0;
					}
					video_receiver_retry_idr_request(video_receiver);
				}
				else if(video_receiver_note_fec_failure(video_receiver))
				{
					// second FEC failure inside the window: escalate
					idr_request_sent = video_receiver_escalate_idr_request(video_receiver, "second FEC failure inside the IDR window");
				}
				else
				{
					// first, isolated FEC failure: do not freeze the picture
					// yet. The following frames may still recover by
					// rewriting their reference frame; the IDR request is
					// escalated if that recovery fails or another FEC
					// failure lands inside the window.
					idr_deferred = true;
					CHIAKI_LOGI(video_receiver->log, "FEC failed, deferring IDR request pending reference recovery");
				}
				ChiakiEvent event = { 0 };
				event.type = CHIAKI_EVENT_VIDEO_FEC_FAILURE;
				event.video_fec_failure.frame_index = video_receiver->frame_index_cur;
				event.video_fec_failure.idr_request_sent = idr_request_sent;
				event.video_fec_failure.idr_deferred = idr_deferred;
				chiaki_session_send_event(video_receiver->session, &event);
			}
		int32_t lost = video_receiver->frame_index_cur - next_frame_expected + 1;
		chiaki_mutex_lock(&video_receiver->frames_lost_mutex);
		video_receiver->frames_lost += lost;
		video_receiver->frames_lost_total += lost;
		chiaki_mutex_unlock(&video_receiver->frames_lost_mutex);
		video_receiver->frame_index_prev = video_receiver->frame_index_cur;
	}
		CHIAKI_LOGW(video_receiver->log, "Failed to complete frame %d", (int)video_receiver->frame_index_cur);
		return CHIAKI_ERR_UNKNOWN;
	}

	bool succ = flush_result != CHIAKI_FRAME_PROCESSOR_FLUSH_RESULT_FEC_FAILED;
	bool recovered = false;

	ChiakiBitstreamSlice slice;
	if(chiaki_bitstream_slice(&video_receiver->bitstream, frame, frame_size, &slice))
	{
		// a fresh I frame starts a new GOP: earlier FEC failures no
		// longer count towards the two-stage IDR window
		if(slice.slice_type == CHIAKI_BITSTREAM_SLICE_I)
			video_receiver_reset_fec_failure_window(video_receiver);

		if(chiaki_video_receiver_get_waiting_for_idr(video_receiver))
		{
			if(slice.slice_type == CHIAKI_BITSTREAM_SLICE_I)
			{
				chiaki_video_receiver_set_waiting_for_idr(video_receiver, false);
				CHIAKI_LOGI(video_receiver->log, "Received IDR frame, resuming decode");
			}
			else
			{
				CHIAKI_LOGV(video_receiver->log, "Skipping P-frame %d while waiting for IDR", (int)video_receiver->frame_index_cur);
				video_receiver_retry_idr_request(video_receiver);
				video_receiver->frame_index_prev = video_receiver->frame_index_cur;
				return CHIAKI_ERR_SUCCESS;
			}
		}

		if(slice.slice_type == CHIAKI_BITSTREAM_SLICE_P)
		{
			ChiakiSeqNum16 ref_frame_index = video_receiver->frame_index_cur - slice.reference_frame - 1;
			if(slice.reference_frame != 0xff && !have_ref_frame(video_receiver, ref_frame_index))
			{
				for(unsigned i=slice.reference_frame+1; i<16; i++)
				{
					ChiakiSeqNum16 ref_frame_index_new = video_receiver->frame_index_cur - i - 1;
					if(have_ref_frame(video_receiver, ref_frame_index_new))
					{
						if(chiaki_bitstream_slice_set_reference_frame(&video_receiver->bitstream, frame, frame_size, i))
						{
							recovered = true;
							CHIAKI_LOGW(video_receiver->log, "Missing reference frame %d for decoding frame %d -> changed to %d", (int)ref_frame_index, (int)video_receiver->frame_index_cur, (int)ref_frame_index_new);
						}
						break;
					}
				}
				if(!recovered)
				{
					succ = false;
					chiaki_mutex_lock(&video_receiver->frames_lost_mutex);
					video_receiver->frames_lost++;
					video_receiver->frames_lost_total++;
					chiaki_mutex_unlock(&video_receiver->frames_lost_mutex);
					CHIAKI_LOGW(video_receiver->log, "Missing reference frame %d for decoding frame %d", (int)ref_frame_index, (int)video_receiver->frame_index_cur);
					// reference recovery failed: the reference chain is
					// broken and later P-frames will keep missing it, so
					// escalate to an IDR request (stage two). When the
					// request cannot be sent, the next unrecoverable
					// frame retries it.
					if(video_receiver->session->connect_info.enable_idr_on_fec_failure)
						video_receiver_escalate_idr_request(video_receiver, "reference recovery failed");
				}
			}
		}
	}

	if(succ && video_receiver->session->video_sample_cb)
	{
		bool cb_succ = video_receiver->session->video_sample_cb(frame, frame_size, video_receiver->frames_lost, recovered, video_receiver->session->video_sample_cb_user);
		chiaki_mutex_lock(&video_receiver->frames_lost_mutex);
		video_receiver->frames_lost = 0;
		chiaki_mutex_unlock(&video_receiver->frames_lost_mutex);
		if(!cb_succ)
		{
			succ = false;
			CHIAKI_LOGW(video_receiver->log, "Video callback did not process frame successfully.");
		}
		else
		{
			add_ref_frame(video_receiver, video_receiver->frame_index_cur);
			CHIAKI_LOGV(video_receiver->log, "Added reference %c frame %d", slice.slice_type == CHIAKI_BITSTREAM_SLICE_I ? 'I' : 'P', (int)video_receiver->frame_index_cur);
		}
	}

	video_receiver->frame_index_prev = video_receiver->frame_index_cur;

	if(succ)
		video_receiver->frame_index_prev_complete = video_receiver->frame_index_cur;

	return CHIAKI_ERR_SUCCESS;
}
