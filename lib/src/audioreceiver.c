// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL

#include <chiaki/audioreceiver.h>
#include <chiaki/session.h>
#include <chiaki/time.h>

#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <time.h>
#endif

#define CHIAKI_AUDIO_JITTER_PREFILL_MIN 3
#define CHIAKI_AUDIO_JITTER_PREFILL_MAX 6
#define CHIAKI_AUDIO_JITTER_BUFFER_SIZE 8
// After this many consecutive PLC frames (~500 ms at 10 ms/frame) the
// stream is considered stalled for good: playback resets and re-prefills
// when packets resume instead of concealing silence forever.
#define CHIAKI_AUDIO_PLC_MAX_STREAK 50
// On-time deliveries without an underrun before the jitter target
// decays one step back towards the minimum (~2 s at 10 ms/frame).
#define CHIAKI_AUDIO_GOOD_STREAK_DECAY 200
#define CHIAKI_AUDIO_FRAME_DURATION_DEFAULT_US 10000
#define CHIAKI_AUDIO_FRAME_DURATION_MIN_US 5000
#define CHIAKI_AUDIO_FRAME_DURATION_MAX_US 40000

static void chiaki_audio_receiver_frame(ChiakiAudioReceiver *audio_receiver, ChiakiSeqNum16 frame_index, bool is_haptics, uint8_t *buf, size_t buf_size);
static void chiaki_audio_receiver_clear_jitter_buffer(ChiakiAudioReceiver *audio_receiver);
static bool chiaki_audio_receiver_store_audio_frame_locked(ChiakiAudioReceiver *audio_receiver, ChiakiSeqNum16 frame_index, const uint8_t *buf, size_t buf_size);
static int chiaki_audio_receiver_find_audio_slot(const ChiakiAudioReceiver *audio_receiver, ChiakiSeqNum16 frame_index);
static int chiaki_audio_receiver_find_oldest_audio_slot(const ChiakiAudioReceiver *audio_receiver);
static int chiaki_audio_receiver_find_newest_audio_slot(const ChiakiAudioReceiver *audio_receiver);
static void chiaki_audio_receiver_note_delivery_locked(ChiakiAudioReceiver *audio_receiver, bool plc);
static void chiaki_audio_receiver_deliver(ChiakiAudioReceiver *audio_receiver, ChiakiAudioSinkFrame frame_cb, uint8_t *buf, size_t buf_size, void *user);
static void *chiaki_audio_receiver_plc_thread(void *arg);
static void chiaki_audio_receiver_sleep_us(uint64_t us);

CHIAKI_EXPORT ChiakiErrorCode chiaki_audio_receiver_init(ChiakiAudioReceiver *audio_receiver, ChiakiSession *session, ChiakiPacketStats *packet_stats)
{
	audio_receiver->session = session;
	audio_receiver->log = session->log;
	audio_receiver->packet_stats = packet_stats;

	audio_receiver->frame_index_prev = 0;
	audio_receiver->next_frame_index = 0;
	audio_receiver->next_frame_index_valid = false;
	audio_receiver->playback_started = false;
	audio_receiver->frame_index_startup = true;
	audio_receiver->jitter_buffer_count = 0;
	memset(audio_receiver->jitter_buffer, 0, sizeof(audio_receiver->jitter_buffer));
	audio_receiver->jitter_target = CHIAKI_AUDIO_JITTER_PREFILL_MIN;
	audio_receiver->plc_streak = 0;
	audio_receiver->good_streak = 0;
	audio_receiver->frame_duration_us = CHIAKI_AUDIO_FRAME_DURATION_DEFAULT_US;
	audio_receiver->last_arrival_us = 0;
	audio_receiver->last_delivery_us = 0;
	audio_receiver->plc_thread_running = false;
	audio_receiver->plc_thread_started = false;

	ChiakiErrorCode err = chiaki_mutex_init(&audio_receiver->mutex, false);
	if(err != CHIAKI_ERR_SUCCESS)
		return err;
	err = chiaki_mutex_init(&audio_receiver->delivery_mutex, false);
	if(err != CHIAKI_ERR_SUCCESS)
	{
		chiaki_mutex_fini(&audio_receiver->mutex);
		return err;
	}

	// PLC timer thread: generates Opus packet-loss concealment frames
	// (frame_cb with NULL buffer) while the network stalls, so the
	// decoder keeps its cadence instead of starving. If the thread
	// cannot be created, packet-driven concealment still works.
	audio_receiver->plc_thread_running = true;
	err = chiaki_thread_create(&audio_receiver->plc_thread, chiaki_audio_receiver_plc_thread, audio_receiver);
	if(err != CHIAKI_ERR_SUCCESS)
	{
		CHIAKI_LOGW(audio_receiver->log, "Failed to create audio PLC timer thread: %s", chiaki_error_string(err));
		audio_receiver->plc_thread_running = false;
	}
	else
		audio_receiver->plc_thread_started = true;

	return CHIAKI_ERR_SUCCESS;
}

CHIAKI_EXPORT void chiaki_audio_receiver_fini(ChiakiAudioReceiver *audio_receiver)
{
	if(audio_receiver->plc_thread_started)
	{
		ChiakiErrorCode err = chiaki_mutex_lock(&audio_receiver->mutex);
		if(err == CHIAKI_ERR_SUCCESS)
		{
			audio_receiver->plc_thread_running = false;
			chiaki_mutex_unlock(&audio_receiver->mutex);
		}
		else
			audio_receiver->plc_thread_running = false;
		chiaki_thread_join(&audio_receiver->plc_thread, NULL);
		audio_receiver->plc_thread_started = false;
	}
	chiaki_audio_receiver_clear_jitter_buffer(audio_receiver);
	chiaki_mutex_fini(&audio_receiver->delivery_mutex);
	chiaki_mutex_fini(&audio_receiver->mutex);
}

CHIAKI_EXPORT void chiaki_audio_receiver_stream_info(ChiakiAudioReceiver *audio_receiver, ChiakiAudioHeader *audio_header)
{
	ChiakiAudioSinkHeader header_cb = NULL;
	void *header_cb_user = NULL;

	ChiakiErrorCode err = chiaki_mutex_lock(&audio_receiver->mutex);
	if(err != CHIAKI_ERR_SUCCESS)
	{
		CHIAKI_LOGE(audio_receiver->log, "Failed to lock audio receiver mutex: %s", chiaki_error_string(err));
		return;
	}

	CHIAKI_LOGI(audio_receiver->log, "Audio Header:");
	CHIAKI_LOGI(audio_receiver->log, "  channels = %d", audio_header->channels);
	CHIAKI_LOGI(audio_receiver->log, "  bits = %d", audio_header->bits);
	CHIAKI_LOGI(audio_receiver->log, "  rate = %d", audio_header->rate);
	CHIAKI_LOGI(audio_receiver->log, "  frame size = %d", audio_header->frame_size);
	CHIAKI_LOGI(audio_receiver->log, "  unknown = %d", audio_header->unknown);

	header_cb = audio_receiver->session->audio_sink.header_cb;
	header_cb_user = audio_receiver->session->audio_sink.user;

	audio_receiver->frame_index_prev = 0;
	audio_receiver->next_frame_index = 0;
	audio_receiver->next_frame_index_valid = false;
	audio_receiver->playback_started = false;
	audio_receiver->frame_index_startup = true;
	audio_receiver->plc_streak = 0;
	audio_receiver->good_streak = 0;
	audio_receiver->last_arrival_us = 0;
	audio_receiver->last_delivery_us = 0;
	if(audio_header->rate > 0 && audio_header->frame_size > 0)
	{
		uint64_t duration_us = (uint64_t)audio_header->frame_size * 1000000 / (uint64_t)audio_header->rate;
		if(duration_us < CHIAKI_AUDIO_FRAME_DURATION_MIN_US)
			duration_us = CHIAKI_AUDIO_FRAME_DURATION_MIN_US;
		else if(duration_us > CHIAKI_AUDIO_FRAME_DURATION_MAX_US)
			duration_us = CHIAKI_AUDIO_FRAME_DURATION_MAX_US;
		audio_receiver->frame_duration_us = duration_us;
	}
	chiaki_audio_receiver_clear_jitter_buffer(audio_receiver);

	if(header_cb)
		header_cb(audio_header, header_cb_user);

	err = chiaki_mutex_unlock(&audio_receiver->mutex);
	if(err != CHIAKI_ERR_SUCCESS)
	{
		CHIAKI_LOGE(audio_receiver->log, "Failed to unlock audio receiver mutex: %s", chiaki_error_string(err));
		return;
	}
}

CHIAKI_EXPORT void chiaki_audio_receiver_av_packet(ChiakiAudioReceiver *audio_receiver, ChiakiTakionAVPacket *packet)
{
	if(packet->codec != 5)
	{
		CHIAKI_LOGE(audio_receiver->log, "Received Audio Packet with unknown Codec");
		return;
	}

	uint8_t source_units_count = chiaki_takion_av_packet_audio_source_units_count(packet);
	uint8_t fec_units_count = chiaki_takion_av_packet_audio_fec_units_count(packet);
	uint8_t unit_size = chiaki_takion_av_packet_audio_unit_size(packet);

	if(!packet->data_size)
	{
		CHIAKI_LOGE(audio_receiver->log, "Audio AV Packet is empty");
		return;
	}

	if((uint16_t)fec_units_count + (uint16_t)source_units_count != packet->units_in_frame_total)
	{
		CHIAKI_LOGE(audio_receiver->log, "Source Units + FEC Units != Total Units in Audio AV Packet");
		return;
	}

	if(packet->data_size != (size_t)unit_size * (size_t)packet->units_in_frame_total)
	{
		CHIAKI_LOGE(audio_receiver->log, "Audio AV Packet size mismatch %#llx vs %#llx",
			(unsigned long long)packet->data_size,
			(unsigned long long)(unit_size * packet->units_in_frame_total));
		return;
	}

	if(packet->frame_index > (1 << 15))
		audio_receiver->frame_index_startup = false;

	for(size_t i = 0; i < source_units_count + fec_units_count; i++)
	{
		ChiakiSeqNum16 frame_index;
		if(i < source_units_count)
			frame_index = packet->frame_index + i;
		else
		{
			size_t fec_index = i - source_units_count;
			if(audio_receiver->frame_index_startup && packet->frame_index + fec_index < fec_units_count + 1)
				continue;
			frame_index = packet->frame_index - fec_units_count + fec_index;
		}

		chiaki_audio_receiver_frame(audio_receiver, frame_index, packet->is_haptics, packet->data + unit_size * i, unit_size);
	}

	if(audio_receiver->packet_stats)
		chiaki_packet_stats_push_seq(audio_receiver->packet_stats, packet->frame_index);
}

static void chiaki_audio_receiver_frame(ChiakiAudioReceiver *audio_receiver, ChiakiSeqNum16 frame_index, bool is_haptics, uint8_t *buf, size_t buf_size)
{
	while(true)
	{
		ChiakiAudioSinkFrame frame_cb = NULL;
		void *frame_cb_user = NULL;
		uint8_t *deliver_buf = NULL;
		size_t deliver_buf_size = 0;
		bool deliver_owned_buf = false;

		ChiakiErrorCode err = chiaki_mutex_lock(&audio_receiver->mutex);
		if(err != CHIAKI_ERR_SUCCESS)
		{
			CHIAKI_LOGE(audio_receiver->log, "Failed to lock audio receiver mutex: %s", chiaki_error_string(err));
			return;
		}

		if(is_haptics)
		{
			if(chiaki_seq_num_16_gt(frame_index, audio_receiver->frame_index_prev))
			{
				audio_receiver->frame_index_prev = frame_index;
				frame_cb = audio_receiver->session->haptics_sink.frame_cb;
				frame_cb_user = audio_receiver->session->haptics_sink.user;
				deliver_buf = buf;
				deliver_buf_size = buf_size;
			}
			err = chiaki_mutex_unlock(&audio_receiver->mutex);
			if(err != CHIAKI_ERR_SUCCESS)
			{
				CHIAKI_LOGE(audio_receiver->log, "Failed to unlock audio receiver mutex: %s", chiaki_error_string(err));
				return;
			}
			if(frame_cb)
				frame_cb(deliver_buf, deliver_buf_size, frame_cb_user);
			return;
		}

		if(buf)
		{
			audio_receiver->last_arrival_us = chiaki_time_now_monotonic_us();
			if(audio_receiver->next_frame_index_valid && chiaki_seq_num_16_lt(frame_index, audio_receiver->next_frame_index))
				goto unlock_and_exit;

			if(!chiaki_audio_receiver_store_audio_frame_locked(audio_receiver, frame_index, buf, buf_size))
				goto unlock_and_exit;
			buf = NULL;
			buf_size = 0;
		}

		if(!audio_receiver->playback_started && audio_receiver->jitter_buffer_count >= audio_receiver->jitter_target)
		{
			int oldest = chiaki_audio_receiver_find_oldest_audio_slot(audio_receiver);
			if(oldest >= 0)
			{
				audio_receiver->next_frame_index = audio_receiver->jitter_buffer[oldest].frame_index;
				audio_receiver->next_frame_index_valid = true;
				audio_receiver->playback_started = true;
			}
		}

		if(audio_receiver->playback_started && audio_receiver->next_frame_index_valid)
		{
			int slot = chiaki_audio_receiver_find_audio_slot(audio_receiver, audio_receiver->next_frame_index);
			if(slot >= 0)
			{
				frame_cb = audio_receiver->session->audio_sink.frame_cb;
				frame_cb_user = audio_receiver->session->audio_sink.user;
				deliver_buf = audio_receiver->jitter_buffer[slot].buf;
				deliver_buf_size = audio_receiver->jitter_buffer[slot].buf_size;
				deliver_owned_buf = true;
				audio_receiver->jitter_buffer[slot].buf = NULL;
				audio_receiver->jitter_buffer[slot].buf_size = 0;
				audio_receiver->jitter_buffer[slot].occupied = false;
				audio_receiver->jitter_buffer_count--;
				audio_receiver->frame_index_prev = audio_receiver->next_frame_index;
				audio_receiver->next_frame_index++;
				chiaki_audio_receiver_note_delivery_locked(audio_receiver, false);
			}
			else if(audio_receiver->jitter_buffer_count > 0)
			{
				int oldest = chiaki_audio_receiver_find_oldest_audio_slot(audio_receiver);
				int newest = chiaki_audio_receiver_find_newest_audio_slot(audio_receiver);
				bool newer_audio_buffered = oldest >= 0
					&& chiaki_seq_num_16_gt(audio_receiver->jitter_buffer[oldest].frame_index, audio_receiver->next_frame_index);
				bool can_conceal_loss = false;
				if(newer_audio_buffered && newest >= 0)
				{
					if(audio_receiver->jitter_buffer_count >= audio_receiver->jitter_target)
					{
						ChiakiSeqNum16 required_lookahead = audio_receiver->next_frame_index + audio_receiver->jitter_target;
						can_conceal_loss = chiaki_seq_num_16_gt(audio_receiver->jitter_buffer[newest].frame_index, required_lookahead - 1);
					}
					else
					{
						can_conceal_loss = true;
					}
				}
				if(can_conceal_loss)
				{
					frame_cb = audio_receiver->session->audio_sink.frame_cb;
					frame_cb_user = audio_receiver->session->audio_sink.user;
					deliver_buf = NULL;
					deliver_buf_size = 0;
					audio_receiver->frame_index_prev = audio_receiver->next_frame_index;
					audio_receiver->next_frame_index++;
					chiaki_audio_receiver_note_delivery_locked(audio_receiver, true);
				}
			}
		}

unlock_and_exit:
		err = chiaki_mutex_unlock(&audio_receiver->mutex);
		if(err != CHIAKI_ERR_SUCCESS)
		{
			CHIAKI_LOGE(audio_receiver->log, "Failed to unlock audio receiver mutex: %s", chiaki_error_string(err));
			if(deliver_owned_buf)
				free(deliver_buf);
			return;
		}

		if(!frame_cb)
			return;

		chiaki_audio_receiver_deliver(audio_receiver, frame_cb, deliver_buf, deliver_buf_size, frame_cb_user);
		if(deliver_owned_buf)
			free(deliver_buf);
	}
}

static void chiaki_audio_receiver_clear_jitter_buffer(ChiakiAudioReceiver *audio_receiver)
{
	for(size_t i = 0; i < CHIAKI_AUDIO_JITTER_BUFFER_SIZE; i++)
	{
		free(audio_receiver->jitter_buffer[i].buf);
		audio_receiver->jitter_buffer[i].buf = NULL;
		audio_receiver->jitter_buffer[i].buf_size = 0;
		audio_receiver->jitter_buffer[i].occupied = false;
	}
	audio_receiver->jitter_buffer_count = 0;
}

static int chiaki_audio_receiver_find_audio_slot(const ChiakiAudioReceiver *audio_receiver, ChiakiSeqNum16 frame_index)
{
	for(size_t i = 0; i < CHIAKI_AUDIO_JITTER_BUFFER_SIZE; i++)
	{
		if(audio_receiver->jitter_buffer[i].occupied && audio_receiver->jitter_buffer[i].frame_index == frame_index)
			return (int)i;
	}
	return -1;
}

static int chiaki_audio_receiver_find_oldest_audio_slot(const ChiakiAudioReceiver *audio_receiver)
{
	int oldest = -1;
	for(size_t i = 0; i < CHIAKI_AUDIO_JITTER_BUFFER_SIZE; i++)
	{
		if(!audio_receiver->jitter_buffer[i].occupied)
			continue;
		if(oldest < 0 || chiaki_seq_num_16_lt(audio_receiver->jitter_buffer[i].frame_index,
			audio_receiver->jitter_buffer[oldest].frame_index))
			oldest = (int)i;
	}
	return oldest;
}

static int chiaki_audio_receiver_find_newest_audio_slot(const ChiakiAudioReceiver *audio_receiver)
{
	int newest = -1;
	for(size_t i = 0; i < CHIAKI_AUDIO_JITTER_BUFFER_SIZE; i++)
	{
		if(!audio_receiver->jitter_buffer[i].occupied)
			continue;
		if(newest < 0 || chiaki_seq_num_16_gt(audio_receiver->jitter_buffer[i].frame_index,
			audio_receiver->jitter_buffer[newest].frame_index))
			newest = (int)i;
	}
	return newest;
}

static bool chiaki_audio_receiver_store_audio_frame_locked(ChiakiAudioReceiver *audio_receiver, ChiakiSeqNum16 frame_index, const uint8_t *buf, size_t buf_size)
{
	if(chiaki_audio_receiver_find_audio_slot(audio_receiver, frame_index) >= 0)
		return false;

	int free_slot = -1;
	for(size_t i = 0; i < CHIAKI_AUDIO_JITTER_BUFFER_SIZE; i++)
	{
		if(!audio_receiver->jitter_buffer[i].occupied)
		{
			free_slot = (int)i;
			break;
		}
	}

	if(free_slot < 0)
	{
		// Buffer full: drop the oldest frame so the buffer window
		// slides forward and latency stays bounded. The dropped
		// index is concealed with PLC on delivery if it was next.
		// A frame older than everything buffered is too late to be
		// useful and is dropped instead.
		int oldest = chiaki_audio_receiver_find_oldest_audio_slot(audio_receiver);
		if(oldest < 0)
			return false;
		if(chiaki_seq_num_16_lt(frame_index, audio_receiver->jitter_buffer[oldest].frame_index))
			return false;
		free(audio_receiver->jitter_buffer[oldest].buf);
		audio_receiver->jitter_buffer[oldest].buf = NULL;
		audio_receiver->jitter_buffer[oldest].buf_size = 0;
		audio_receiver->jitter_buffer[oldest].occupied = false;
		audio_receiver->jitter_buffer_count--;
		free_slot = oldest;
	}

	uint8_t *copy = NULL;
	if(buf_size > 0)
	{
		copy = malloc(buf_size);
		if(!copy)
			return false;
		memcpy(copy, buf, buf_size);
	}

	audio_receiver->jitter_buffer[free_slot].occupied = true;
	audio_receiver->jitter_buffer[free_slot].frame_index = frame_index;
	audio_receiver->jitter_buffer[free_slot].buf = copy;
	audio_receiver->jitter_buffer[free_slot].buf_size = buf_size;
	audio_receiver->jitter_buffer_count++;
	return true;
}

static void chiaki_audio_receiver_deliver(ChiakiAudioReceiver *audio_receiver, ChiakiAudioSinkFrame frame_cb, uint8_t *buf, size_t buf_size, void *user)
{
	// Serialize sink deliveries between the packet thread and the PLC
	// timer thread; if locking fails, fall back to delivering unlocked
	// (the previous behaviour) rather than dropping audio.
	bool locked = chiaki_mutex_lock(&audio_receiver->delivery_mutex) == CHIAKI_ERR_SUCCESS;
	frame_cb(buf, buf_size, user);
	if(locked)
		chiaki_mutex_unlock(&audio_receiver->delivery_mutex);
}

static void chiaki_audio_receiver_note_delivery_locked(ChiakiAudioReceiver *audio_receiver, bool plc)
{
	audio_receiver->last_delivery_us = chiaki_time_now_monotonic_us();
	if(plc)
	{
		// An underrun/concealment: grow the jitter target so the
		// next loss is absorbed by buffering instead of PLC.
		if(audio_receiver->jitter_target < CHIAKI_AUDIO_JITTER_PREFILL_MAX)
			audio_receiver->jitter_target++;
		if(audio_receiver->plc_streak < UINT8_MAX)
			audio_receiver->plc_streak++;
		audio_receiver->good_streak = 0;
	}
	else
	{
		audio_receiver->plc_streak = 0;
		audio_receiver->good_streak++;
		if(audio_receiver->good_streak >= CHIAKI_AUDIO_GOOD_STREAK_DECAY)
		{
			audio_receiver->good_streak = 0;
			if(audio_receiver->jitter_target > CHIAKI_AUDIO_JITTER_PREFILL_MIN)
				audio_receiver->jitter_target--;
		}
	}
}

static void chiaki_audio_receiver_sleep_us(uint64_t us)
{
#ifdef _WIN32
	Sleep((DWORD)((us + 999) / 1000));
#else
	struct timespec ts;
	ts.tv_sec = (time_t)(us / 1000000);
	ts.tv_nsec = (long)((us % 1000000) * 1000);
	nanosleep(&ts, NULL);
#endif
}

static void *chiaki_audio_receiver_plc_thread(void *arg)
{
	ChiakiAudioReceiver *audio_receiver = arg;

	while(true)
	{
		uint64_t sleep_us = CHIAKI_AUDIO_FRAME_DURATION_DEFAULT_US;
		ChiakiErrorCode err = chiaki_mutex_lock(&audio_receiver->mutex);
		if(err != CHIAKI_ERR_SUCCESS)
			break;
		if(!audio_receiver->plc_thread_running)
		{
			chiaki_mutex_unlock(&audio_receiver->mutex);
			break;
		}
		if(audio_receiver->frame_duration_us > 0)
			sleep_us = audio_receiver->frame_duration_us;
		chiaki_mutex_unlock(&audio_receiver->mutex);

		chiaki_audio_receiver_sleep_us(sleep_us);

		ChiakiAudioSinkFrame frame_cb = NULL;
		void *frame_cb_user = NULL;
		uint8_t *deliver_buf = NULL;
		size_t deliver_buf_size = 0;
		bool deliver_owned_buf = false;

		err = chiaki_mutex_lock(&audio_receiver->mutex);
		if(err != CHIAKI_ERR_SUCCESS)
			break;
		if(!audio_receiver->plc_thread_running)
		{
			chiaki_mutex_unlock(&audio_receiver->mutex);
			break;
		}

		if(audio_receiver->playback_started && audio_receiver->next_frame_index_valid &&
			audio_receiver->last_delivery_us > 0)
		{
			uint64_t now_us = chiaki_time_now_monotonic_us();
			uint64_t duration_us = audio_receiver->frame_duration_us > 0
				? audio_receiver->frame_duration_us
				: CHIAKI_AUDIO_FRAME_DURATION_DEFAULT_US;
			bool delivery_due = now_us >= audio_receiver->last_delivery_us &&
				now_us - audio_receiver->last_delivery_us >= duration_us;
			if(delivery_due)
			{
				int slot = chiaki_audio_receiver_find_audio_slot(audio_receiver, audio_receiver->next_frame_index);
				if(slot >= 0)
				{
					// A buffered frame is due but no packet arrived
					// to trigger delivery (stall right after a gap):
					// deliver it on cadence.
					frame_cb = audio_receiver->session->audio_sink.frame_cb;
					frame_cb_user = audio_receiver->session->audio_sink.user;
					deliver_buf = audio_receiver->jitter_buffer[slot].buf;
					deliver_buf_size = audio_receiver->jitter_buffer[slot].buf_size;
					deliver_owned_buf = true;
					audio_receiver->jitter_buffer[slot].buf = NULL;
					audio_receiver->jitter_buffer[slot].buf_size = 0;
					audio_receiver->jitter_buffer[slot].occupied = false;
					audio_receiver->jitter_buffer_count--;
					audio_receiver->frame_index_prev = audio_receiver->next_frame_index;
					audio_receiver->next_frame_index++;
					chiaki_audio_receiver_note_delivery_locked(audio_receiver, false);
				}
				else if(audio_receiver->last_arrival_us > 0 &&
					now_us >= audio_receiver->last_arrival_us &&
					now_us - audio_receiver->last_arrival_us >= duration_us)
				{
					// Network stall: no frame for the next index and
					// nothing has arrived for a full frame duration.
					// Deliver PLC (NULL buffer -> opus_decode PLC in
					// the sink) and advance, keeping decoder cadence.
					// While packets still arrive, the packet-driven
					// concealment in chiaki_audio_receiver_frame()
					// handles losses with its lookahead instead.
					if(audio_receiver->plc_streak >= CHIAKI_AUDIO_PLC_MAX_STREAK)
					{
						// Long stall: stop concealing and re-prefill
						// from scratch when packets resume.
						audio_receiver->playback_started = false;
						audio_receiver->next_frame_index_valid = false;
						audio_receiver->plc_streak = 0;
						chiaki_audio_receiver_clear_jitter_buffer(audio_receiver);
					}
					else
					{
						frame_cb = audio_receiver->session->audio_sink.frame_cb;
						frame_cb_user = audio_receiver->session->audio_sink.user;
						deliver_buf = NULL;
						deliver_buf_size = 0;
						audio_receiver->frame_index_prev = audio_receiver->next_frame_index;
						audio_receiver->next_frame_index++;
						chiaki_audio_receiver_note_delivery_locked(audio_receiver, true);
					}
				}
			}
		}

		err = chiaki_mutex_unlock(&audio_receiver->mutex);
		if(err != CHIAKI_ERR_SUCCESS)
		{
			if(deliver_owned_buf)
				free(deliver_buf);
			break;
		}

		if(frame_cb)
			chiaki_audio_receiver_deliver(audio_receiver, frame_cb, deliver_buf, deliver_buf_size, frame_cb_user);
		if(deliver_owned_buf)
			free(deliver_buf);
	}

	return NULL;
}
