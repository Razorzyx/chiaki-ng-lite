// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL

#include <chiaki/packetstats.h>
#include <chiaki/log.h>
#include <assert.h>

CHIAKI_EXPORT ChiakiErrorCode chiaki_packet_stats_init(ChiakiPacketStats *stats)
{
	ChiakiErrorCode err = chiaki_mutex_init(&stats->mutex, false);
	if(err != CHIAKI_ERR_SUCCESS)
		return err;
	err = chiaki_mutex_lock(&stats->mutex);
	assert(err == CHIAKI_ERR_SUCCESS);
	stats->gen_received = 0;
	stats->gen_lost = 0;
	stats->gen_lost_recovered = 0;
	stats->seq_min = 0;
	stats->seq_max = 0;
	stats->seq_received = 0;
	err = chiaki_mutex_unlock(&stats->mutex);
	return err;
}

CHIAKI_EXPORT void chiaki_packet_stats_fini(ChiakiPacketStats *stats)
{
	chiaki_mutex_fini(&stats->mutex);
}

static void reset_stats(ChiakiPacketStats *stats)
{
	stats->gen_received = 0;
	stats->gen_lost = 0;
	stats->gen_lost_recovered = 0;
	stats->seq_min = (ChiakiSeqNum16)(stats->seq_max + 1);
	stats->seq_received = 0;
}

CHIAKI_EXPORT void chiaki_packet_stats_reset(ChiakiPacketStats *stats)
{
	chiaki_mutex_lock(&stats->mutex);
	reset_stats(stats);
	chiaki_mutex_unlock(&stats->mutex);
}

CHIAKI_EXPORT void chiaki_packet_stats_push_generation(ChiakiPacketStats *stats, uint64_t received, uint64_t lost)
{
	chiaki_packet_stats_push_generation_fec(stats, received, lost, 0);
}

CHIAKI_EXPORT void chiaki_packet_stats_push_generation_fec(ChiakiPacketStats *stats, uint64_t received, uint64_t lost, uint64_t lost_recovered)
{
	if(lost_recovered > lost)
		lost_recovered = lost;
	chiaki_mutex_lock(&stats->mutex);
	stats->gen_received += received;
	stats->gen_lost += lost;
	stats->gen_lost_recovered += lost_recovered;
	chiaki_mutex_unlock(&stats->mutex);
}

CHIAKI_EXPORT void chiaki_packet_stats_push_seq(ChiakiPacketStats *stats, ChiakiSeqNum16 seq_num)
{
	chiaki_mutex_lock(&stats->mutex);
	if(stats->seq_received == 0 && stats->seq_min == stats->seq_max)
	{
		// first packet ever: start the window at this seq
		stats->seq_min = seq_num;
		stats->seq_max = seq_num;
		stats->seq_received = 1;
	}
	else if(!chiaki_seq_num_16_lt(seq_num, stats->seq_min))
	{
		stats->seq_received++;
		if(chiaki_seq_num_16_gt(seq_num, stats->seq_max))
			stats->seq_max = seq_num;
	}
	// else: late/duplicate packet from before this window, ignore
	chiaki_mutex_unlock(&stats->mutex);
}

CHIAKI_EXPORT void chiaki_packet_stats_get(ChiakiPacketStats *stats, bool reset, uint64_t *received, uint64_t *lost)
{
	chiaki_packet_stats_get_ex(stats, reset, received, lost, NULL);
}

CHIAKI_EXPORT void chiaki_packet_stats_get_ex(ChiakiPacketStats *stats, bool reset, uint64_t *received, uint64_t *lost, uint64_t *lost_recovered)
{
	chiaki_mutex_lock(&stats->mutex);

	// gen
	*received = stats->gen_received;
	*lost = stats->gen_lost;
	if(lost_recovered)
		*lost_recovered = stats->gen_lost_recovered;

	//CHIAKI_LOGD(NULL, "gen received: %llu, lost: %llu",
	//		(unsigned long long)stats->gen_received,
	//		(unsigned long long)stats->gen_lost);

	// seq
	uint64_t seq_lost = 0;
	if(stats->seq_received > 0)
	{
		// inclusive window [seq_min, seq_max]; cast keeps the diff correct across the uint16 wrap
		uint64_t seq_expected = (uint64_t)(ChiakiSeqNum16)(stats->seq_max - stats->seq_min) + 1;
		seq_lost = seq_expected > stats->seq_received ? seq_expected - stats->seq_received : 0;
	}
	*received += stats->seq_received;
	*lost += seq_lost;

	//CHIAKI_LOGD(NULL, "seq received: %llu, lost: %llu",
	//		(unsigned long long)stats->seq_received,
	//		(unsigned long long)seq_lost);

	if(reset)
		reset_stats(stats);
	chiaki_mutex_unlock(&stats->mutex);
}
