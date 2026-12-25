#include "lip_sync_clock.h"

#include <algorithm>
#include <cmath>

#include "base/ovlibrary/clock.h"

#define OV_LOG_TAG "LipSyncClock"

namespace
{
constexpr int64_t kMaxSrJitterClampSeconds = 5;

// Convert 1900-epoch Q32.32 NTP timestamp directly to track ticks using 64-bit
// integer arithmetic. Preserves both sub-tick precision and the absolute NTP
// epoch required by TimestampMode::Original across independent streams
// (4.29e9 * 90000 = 3.86e14 << INT64_MAX).
int64_t ConvertNtpToTicks(uint32_t ntp_msw, uint32_t ntp_lsw, uint64_t clock_rate, double timebase)
{
	if (clock_rate > 0)
	{
		uint64_t sec = static_cast<uint64_t>(ntp_msw);
		uint64_t frac = static_cast<uint64_t>(ntp_lsw);
		return static_cast<int64_t>(sec * clock_rate + ((frac * clock_rate + (1ULL << 31)) >> 32));
	}

	double sec = static_cast<double>(ntp_msw) + (static_cast<double>(ntp_lsw) / 4294967296.0);
	return static_cast<int64_t>(std::llround(sec / timebase));
}
}  // namespace

bool LipSyncClock::RegisterRtpClock(uint32_t id, double timebase)
{
	if (timebase <= 0.0)
	{
		return false;
	}

	auto clock = std::make_shared<Clock>();
	clock->_timebase = timebase;
	long long rounded_rate = std::llround(1.0 / timebase);
	if (rounded_rate > 0)
	{
		clock->_clock_rate = static_cast<uint64_t>(rounded_rate);
	}

	std::lock_guard<std::shared_mutex> lock(_map_lock);
	_clock_map.emplace(id, clock);

	return true;
}

bool LipSyncClock::IsEnabled()
{
	std::shared_lock<std::shared_mutex> lock(_map_lock);
	return !_clock_map.empty() && _clock_enabled_map.size() == _clock_map.size();
}

std::shared_ptr<LipSyncClock::Clock> LipSyncClock::GetClock(uint32_t id)
{
	std::shared_lock<std::shared_mutex> lock(_map_lock);
	auto it = _clock_map.find(id);
	if (it == _clock_map.end())
	{
		return nullptr;
	}
	return it->second;
}

int64_t LipSyncClock::EvalSrOffset(const Clock &clock, int64_t extended_dts)
{
	if (extended_dts <= clock._slew_start_dts)
	{
		return clock._slew_start_offset;
	}

	if (clock._target_sr_offset >= clock._slew_start_offset)
	{
		return clock._target_sr_offset;
	}

	int64_t diff = clock._slew_start_offset - clock._target_sr_offset;
	int64_t slew = std::min<int64_t>(diff, (extended_dts - clock._slew_start_dts) / 2);
	return clock._slew_start_offset - slew;
}

std::optional<uint64_t> LipSyncClock::PeekPTS(uint32_t id, uint32_t rtp_timestamp)
{
	auto clock = GetClock(id);
	if (clock == nullptr)
	{
		return {};
	}

	std::lock_guard<std::mutex> lock(clock->_lock);
	if (clock->_updated == false)
	{
		return {};
	}

	int64_t extended_rtp = 0;
	if (clock->_first_rtp)
	{
		int32_t initial_diff = static_cast<int32_t>(rtp_timestamp - clock->_last_rtcp_timestamp);
		extended_rtp = clock->_extended_rtcp_timestamp + initial_diff;
	}
	else
	{
		int32_t rtp_delta = static_cast<int32_t>(rtp_timestamp - clock->_last_rtp_timestamp);
		extended_rtp = clock->_extended_rtp_timestamp + rtp_delta;
	}

	int64_t sr_offset = clock->_first_rtp ? clock->_target_sr_offset : EvalSrOffset(*clock, extended_rtp);
	int64_t pts = std::max<int64_t>(0, extended_rtp + sr_offset);
	return static_cast<uint64_t>(pts);
}

std::optional<uint64_t> LipSyncClock::CalcPTS(uint32_t id, uint32_t rtp_timestamp,
											  int64_t cts_offset_ticks,
											  bool allow_non_monotonic_pts)
{
	auto clock = GetClock(id);
	if (clock == nullptr)
	{
		return {};
	}

	std::lock_guard<std::mutex> lock(clock->_lock);

	if (clock->_updated == false)
	{
		return {};
	}

	int32_t delta = 0;
	int64_t extended_dts = 0;
	if (clock->_first_rtp)
	{
		// Anchor in the shared 32-bit RTP clock space relative to the SR so a
		// 32-bit wrap between SR and the first RTP packet is handled cleanly.
		int32_t initial_diff = static_cast<int32_t>(rtp_timestamp - clock->_last_rtcp_timestamp);
		clock->_extended_rtp_timestamp = clock->_extended_rtcp_timestamp + initial_diff;
		clock->_last_rtp_timestamp = rtp_timestamp;
		extended_dts = clock->_extended_rtp_timestamp - cts_offset_ticks;
		clock->_max_extended_dts = extended_dts;
		clock->_slew_start_dts = extended_dts;
		clock->_slew_start_offset = clock->_target_sr_offset;
		clock->_first_rtp = false;
	}
	else
	{
		delta = static_cast<int32_t>(rtp_timestamp - clock->_last_rtp_timestamp);
		if (delta >= 0 || allow_non_monotonic_pts)
		{
			clock->_extended_rtp_timestamp += delta;
			clock->_last_rtp_timestamp = rtp_timestamp;
		}
		else
		{
			logtw("RTP timestamp is not monotonic: %u -> %u", clock->_last_rtp_timestamp, rtp_timestamp);
			delta = 0;
		}

		extended_dts = clock->_extended_rtp_timestamp - cts_offset_ticks;
		if (extended_dts > clock->_max_extended_dts)
		{
			clock->_max_extended_dts = extended_dts;
		}
	}

	// Evaluate the SR offset purely as a function of extended_dts so B-frame
	// streams arriving in PTS order (before DTS reordering) still receive
	// monotonic decode timestamps (non-decreasing on 1-tick steps and strictly
	// increasing on steps >= 2 ticks).
	int64_t sr_offset = EvalSrOffset(*clock, extended_dts);
	int64_t pts = std::max<int64_t>(0, clock->_extended_rtp_timestamp + sr_offset);

	logtt("Calc PTS : id(%u) pts(%" PRId64 ") last_rtp_timestamp(%u) rtp_timestamp(%u) delta(%d) extended_rtp_timestamp(%" PRId64 ")",
		  id, pts, clock->_last_rtp_timestamp, rtp_timestamp, delta, clock->_extended_rtp_timestamp);

	return static_cast<uint64_t>(pts);
}

bool LipSyncClock::UpdateSenderReportTime(uint32_t id, uint32_t ntp_msw, uint32_t ntp_lsw, uint32_t rtcp_timestamp)
{
	auto clock = GetClock(id);
	if (clock == nullptr)
	{
		return false;
	}

	// OBS WHIP incorrectly sends RTP Timestamp with 0xFFFFFFFF in the first SR. Below is the code to avoid this.
	if (rtcp_timestamp == 0xFFFFFFFF)
	{
		return false;
	}

	{
		std::lock_guard<std::shared_mutex> map_lock(_map_lock);
		_clock_enabled_map[id] = true;
	}

	std::lock_guard<std::mutex> lock(clock->_lock);

	if (clock->_first_sr == true)
	{
		clock->_extended_rtcp_timestamp = static_cast<int64_t>(rtcp_timestamp);
		clock->_first_sr = false;
	}
	else
	{
		int32_t sr_delta = static_cast<int32_t>(rtcp_timestamp - clock->_last_rtcp_timestamp);
		if (sr_delta < 0)
		{
			logtw("RTCP timestamp is not monotonic: %u -> %u", clock->_last_rtcp_timestamp, rtcp_timestamp);
			return false;
		}

		clock->_extended_rtcp_timestamp += sr_delta;
	}

	clock->_last_rtcp_timestamp = rtcp_timestamp;
	int64_t sr_pts = ConvertNtpToTicks(ntp_msw, ntp_lsw, clock->_clock_rate, clock->_timebase);
	int64_t new_sr_offset = sr_pts - clock->_extended_rtcp_timestamp;

	int64_t max_jitter_clamp = static_cast<int64_t>(
		(clock->_clock_rate > 0 ? clock->_clock_rate : 90000ULL) * kMaxSrJitterClampSeconds);
	if (clock->_updated == false || clock->_first_rtp == true)
	{
		clock->_slew_start_offset = new_sr_offset;
		clock->_target_sr_offset = new_sr_offset;
	}
	else
	{
		int64_t current_offset = EvalSrOffset(*clock, clock->_max_extended_dts);
		if (current_offset > new_sr_offset && (current_offset - new_sr_offset) > max_jitter_clamp)
		{
			// Large backward jump (> 5s): re-anchor immediately.
			clock->_slew_start_dts = clock->_max_extended_dts;
			clock->_slew_start_offset = new_sr_offset;
			clock->_target_sr_offset = new_sr_offset;
		}
		else
		{
			// Anchor transition at _max_extended_dts so any still-arriving frames
			// from the current GOP (extended_dts <= _max_extended_dts) keep a
			// consistent offset while later frames ramp smoothly to new_sr_offset.
			clock->_slew_start_dts = clock->_max_extended_dts;
			clock->_slew_start_offset = current_offset;
			clock->_target_sr_offset = new_sr_offset;
		}
	}
	clock->_updated = true;

	logtt("Update SR : id(%u) NTP(%u/%u) pts(%" PRId64 ") rtp timestamp(%u) extended timestamp (%" PRId64 ")",
		  id, ntp_msw, ntp_lsw, sr_pts, rtcp_timestamp, clock->_extended_rtcp_timestamp);

	return true;
}