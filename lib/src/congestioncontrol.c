// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL

#include <chiaki/congestioncontrol.h>

#define CONGESTION_CONTROL_INTERVAL_MS 200

// Loss reported to the console is smoothed over consecutive windows so a
// single burst does not look like sustained congestion. The smoothing input
// is the post-FEC effective loss (see below), so the weights stay mild:
// 0.6 on the newest window, 0.4 on the running value.
#define CONGESTION_SMOOTH_NEW_WEIGHT 0.6
// Above this raw wire loss, smoothing is bypassed and the current effective
// loss is reported immediately: at that level the path is in real trouble
// and reaction must not lag behind an average.
#define CONGESTION_SMOOTH_BYPASS_LOSS 0.15
// Wire loss belonging to frames FEC still delivered counts at this fraction
// (1/4) instead of in full: the console should not cut bitrate for loss the
// viewer never saw, but the signal must not drop to zero either, since FEC
// headroom is being consumed.
#define CONGESTION_FEC_RECOVERED_LOSS_FACTOR 0.25

static void *congestion_control_thread_func(void *user)
{
	ChiakiCongestionControl *control = user;
	chiaki_thread_set_affinity(CHIAKI_THREAD_NAME_CONGESTION);

	ChiakiErrorCode err = chiaki_bool_pred_cond_lock(&control->stop_cond);
	if(err != CHIAKI_ERR_SUCCESS)
		return NULL;

	// Running smoothed loss; negative until the first measured window so
	// the first report is not dragged down by a synthetic zero history.
	double smoothed_loss = -1.0;
	// Fractional lost packets carried between windows, so sub-packet
	// effective loss (e.g. 1/4 of one recovered unit) is not rounded away.
	double lost_carry = 0.0;

	while(true)
	{
		err = chiaki_bool_pred_cond_timedwait(&control->stop_cond, CONGESTION_CONTROL_INTERVAL_MS);
		if(err != CHIAKI_ERR_TIMEOUT)
			break;

		uint64_t received;
		uint64_t lost;
		uint64_t lost_recovered;
		chiaki_packet_stats_get_ex(control->stats, true, &received, &lost, &lost_recovered);
		ChiakiTakionCongestionPacket packet = { 0 };
		uint64_t total = received + lost;
		// Raw wire loss: kept in packet_loss for local statistics/overlay,
		// exactly as measured, unaffected by the reporting adjustments.
		double raw_loss = total > 0 ? (double)lost / (double)total : 0;
		control->packet_loss = raw_loss;

		// Post-FEC effective loss: recovered loss counts at 1/4, the rest
		// in full. lost_recovered is a subset of lost by construction.
		double effective_loss = raw_loss;
		if(total > 0 && lost_recovered > 0)
		{
			if(lost_recovered > lost)
				lost_recovered = lost;
			double effective_lost = (double)lost
				- (1.0 - CONGESTION_FEC_RECOVERED_LOSS_FACTOR) * (double)lost_recovered;
			effective_loss = effective_lost / (double)total;
		}

		double reported_loss;
		if(total == 0)
		{
			reported_loss = 0;
		}
		else if(raw_loss > CONGESTION_SMOOTH_BYPASS_LOSS)
		{
			// Severe wire loss: report the current post-FEC value at once
			// and re-seed the average so following windows do not lag.
			reported_loss = effective_loss;
			smoothed_loss = effective_loss;
		}
		else if(smoothed_loss < 0)
		{
			smoothed_loss = effective_loss;
			reported_loss = effective_loss;
		}
		else
		{
			smoothed_loss = CONGESTION_SMOOTH_NEW_WEIGHT * effective_loss
				+ (1.0 - CONGESTION_SMOOTH_NEW_WEIGHT) * smoothed_loss;
			reported_loss = smoothed_loss;
		}

		// Existing reported-loss ceiling stays as the safety net.
		if(reported_loss > control->packet_loss_max)
		{
			CHIAKI_LOGD(control->takion->log, "Clamping reported packet loss: raw=%.1f%% effective=%.1f%% reported_max=%.1f%%",
				raw_loss * 100.0, effective_loss * 100.0, control->packet_loss_max * 100.0);
			reported_loss = control->packet_loss_max;
		}

		double lost_units = reported_loss * (double)total + lost_carry;
		uint64_t lost_reported = (uint64_t)lost_units;
		if(lost_reported > total)
			lost_reported = total;
		lost_carry = lost_units - (double)lost_reported;
		if(lost_carry < 0)
			lost_carry = 0;
		uint64_t received_reported = total - lost_reported;

		packet.received = (uint16_t)received_reported;
		packet.lost = (uint16_t)lost_reported;
		CHIAKI_LOGV(control->takion->log, "Sending Congestion Control Packet, received: %u, lost: %u (raw loss %.2f%%, effective %.2f%%, reported %.2f%%)",
			(unsigned int)packet.received, (unsigned int)packet.lost,
			raw_loss * 100.0, effective_loss * 100.0, reported_loss * 100.0);
		chiaki_takion_send_congestion(control->takion, &packet);
	}

	chiaki_bool_pred_cond_unlock(&control->stop_cond);
	return NULL;
}

CHIAKI_EXPORT ChiakiErrorCode chiaki_congestion_control_start(ChiakiCongestionControl *control, ChiakiTakion *takion, ChiakiPacketStats *stats, double packet_loss_max)
{
	control->takion = takion;
	control->stats = stats;
	control->packet_loss_max = packet_loss_max;
	control->packet_loss = 0;

	ChiakiErrorCode err = chiaki_bool_pred_cond_init(&control->stop_cond);
	if(err != CHIAKI_ERR_SUCCESS)
		return err;

	err = chiaki_thread_create(&control->thread, congestion_control_thread_func, control);
	if(err != CHIAKI_ERR_SUCCESS)
	{
		chiaki_bool_pred_cond_fini(&control->stop_cond);
		return err;
	}

	chiaki_thread_set_name(&control->thread, "Chiaki Congestion Control");

	return CHIAKI_ERR_SUCCESS;
}

CHIAKI_EXPORT ChiakiErrorCode chiaki_congestion_control_stop(ChiakiCongestionControl *control)
{
	ChiakiErrorCode err = chiaki_bool_pred_cond_signal(&control->stop_cond);
	if(err != CHIAKI_ERR_SUCCESS)
		return err;

	err = chiaki_thread_join(&control->thread, NULL);
	if(err != CHIAKI_ERR_SUCCESS)
		return err;
	control->thread.thread = 0;

	return chiaki_bool_pred_cond_fini(&control->stop_cond);
}
