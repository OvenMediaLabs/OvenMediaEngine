#include "lip_sync_clock.h"

#include <algorithm>
#include <cmath>
#include <vector>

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
	_clock_map[id] = clock;
	_clock_enabled_map.erase(id);

	return true;
}

void LipSyncClock::LatchStartupSnapshots()
{
	std::shared_lock<std::shared_mutex> map_lock(_map_lock);
	std::vector<std::unique_lock<std::mutex>> clock_locks;
	clock_locks.reserve(_clock_map.size());
	for (auto &[id, clock] : _clock_map)
	{
		if (clock != nullptr)
		{
			clock_locks.emplace_back(clock->_lock);
		}
	}
	for (auto &[id, clock] : _clock_map)
	{
		if (clock != nullptr && clock->_updated && clock->_first_rtp && !clock->_latched_startup_sr.has_value())
		{
			clock->_latched_startup_sr = SrSnapshot{
				clock->_last_rtcp_timestamp,
				clock->_extended_rtcp_timestamp,
				clock->_target_sr_offset};
		}
	}
}

void LipSyncClock::Reset()
{
	std::lock_guard<std::shared_mutex> map_lock(_map_lock);
	_clock_enabled_map.clear();
	for (auto &[id, clock] : _clock_map)
	{
		if (clock == nullptr)
		{
			continue;
		}
		std::lock_guard<std::mutex> clock_lock(clock->_lock);
		++clock->_generation;
		clock->_updated = false;
		clock->_first_sr = true;
		clock->_first_rtp = true;
		clock->_last_rtcp_timestamp = 0;
		clock->_extended_rtcp_timestamp = 0;
		clock->_target_sr_offset = 0;
		clock->_latched_startup_sr.reset();
		clock->_last_rtp_timestamp = 0;
		clock->_extended_rtp_timestamp = 0;
		clock->_has_last_dts = false;
		clock->_last_extended_dts = 0;
		clock->_applied_sr_offset = 0;
	}
}

void LipSyncClock::Clear()
{
	std::lock_guard<std::shared_mutex> map_lock(_map_lock);
	_clock_enabled_map.clear();
	_clock_map.clear();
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

int64_t LipSyncClock::EvaluateSrOffset(Clock &clock, int64_t extended_dts, bool record)
{
	if (!clock._has_last_dts)
	{
		int64_t offset = clock._latched_startup_sr.has_value()
							 ? clock._latched_startup_sr->sr_offset
							 : clock._target_sr_offset;
		if (record)
		{
			clock._latched_startup_sr.reset();
			clock._applied_sr_offset = offset;
			clock._last_extended_dts = extended_dts;
			clock._has_last_dts = true;
		}
		return offset;
	}

	int64_t step_delta = std::max<int64_t>(0, extended_dts - clock._last_extended_dts);
	int64_t prev_offset = clock._applied_sr_offset;
	int64_t chosen_offset = clock._target_sr_offset;
	if (clock._target_sr_offset < prev_offset)
	{
		int64_t diff = prev_offset - clock._target_sr_offset;
		int64_t max_jitter_clamp = static_cast<int64_t>(
			(clock._clock_rate > 0 ? clock._clock_rate : 90000ULL) * kMaxSrJitterClampSeconds);
		if (diff <= max_jitter_clamp)
		{
			// Bound slew by step_delta / 2 (0 when step_delta <= 1) so
			// decode-ordered advances always progress strictly without collision.
			int64_t slew = std::min<int64_t>(diff, step_delta / 2);
			chosen_offset = prev_offset - slew;
		}
	}

	if (record)
	{
		clock._applied_sr_offset = chosen_offset;
		clock._last_extended_dts = extended_dts;
	}
	return chosen_offset;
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
		if (!clock->_latched_startup_sr.has_value())
		{
			clock->_latched_startup_sr = SrSnapshot{
				clock->_last_rtcp_timestamp,
				clock->_extended_rtcp_timestamp,
				clock->_target_sr_offset};
		}
		int32_t initial_diff = static_cast<int32_t>(rtp_timestamp - clock->_latched_startup_sr->rtcp_timestamp);
		extended_rtp = clock->_latched_startup_sr->extended_rtcp_timestamp + initial_diff;
	}
	else
	{
		int32_t rtp_delta = static_cast<int32_t>(rtp_timestamp - clock->_last_rtp_timestamp);
		extended_rtp = clock->_extended_rtp_timestamp + rtp_delta;
	}

	int64_t sr_offset = EvaluateSrOffset(*clock, extended_rtp, /*record=*/false);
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
	int64_t candidate_extended_rtp = 0;
	if (clock->_first_rtp)
	{
		// Anchor in the shared 32-bit RTP clock space relative to the SR
		// (consuming any latched startup SR snapshot) so a 32-bit wrap or
		// concurrent SR update between PeekPTS and CalcPTS is exact.
		uint32_t anchor_rtcp_ts = clock->_latched_startup_sr.has_value()
									  ? clock->_latched_startup_sr->rtcp_timestamp
									  : clock->_last_rtcp_timestamp;
		int64_t anchor_extended_rtcp_ts = clock->_latched_startup_sr.has_value()
											  ? clock->_latched_startup_sr->extended_rtcp_timestamp
											  : clock->_extended_rtcp_timestamp;
		int32_t initial_diff = static_cast<int32_t>(rtp_timestamp - anchor_rtcp_ts);
		candidate_extended_rtp = anchor_extended_rtcp_ts + initial_diff;
	}
	else
	{
		delta = static_cast<int32_t>(rtp_timestamp - clock->_last_rtp_timestamp);
		if (delta >= 0 || allow_non_monotonic_pts)
		{
			candidate_extended_rtp = clock->_extended_rtp_timestamp + delta;
		}
		else
		{
			logtw("RTP timestamp is not monotonic: %u -> %u", clock->_last_rtp_timestamp, rtp_timestamp);
			delta = 0;
			candidate_extended_rtp = clock->_extended_rtp_timestamp;
		}
	}

	int64_t extended_dts = candidate_extended_rtp - cts_offset_ticks;
	if (clock->_has_last_dts && extended_dts < clock->_last_extended_dts)
	{
		logtw("Decode timestamp is not in decode order (caller must reorder first): %" PRId64 " -> %" PRId64,
			  clock->_last_extended_dts, extended_dts);
		return {};
	}

	clock->_extended_rtp_timestamp = candidate_extended_rtp;
	if (clock->_first_rtp || delta >= 0 || allow_non_monotonic_pts)
	{
		clock->_last_rtp_timestamp = rtp_timestamp;
		clock->_first_rtp = false;
	}

	int64_t sr_offset = EvaluateSrOffset(*clock, extended_dts, /*record=*/true);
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

	int64_t sr_pts = 0;
	int64_t extended_rtcp_ts = 0;
	uint64_t generation = 0;
	{
		// Initialize clock state under clock->_lock BEFORE publishing readiness
		// in _clock_enabled_map so readers that observe IsEnabled() == true are
		// guaranteed to see _updated == true.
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
		sr_pts = ConvertNtpToTicks(ntp_msw, ntp_lsw, clock->_clock_rate, clock->_timebase);
		clock->_target_sr_offset = sr_pts - clock->_extended_rtcp_timestamp;
		clock->_updated = true;
		generation = clock->_generation;
		extended_rtcp_ts = clock->_extended_rtcp_timestamp;
	}

	{
		std::lock_guard<std::shared_mutex> map_lock(_map_lock);
		auto it = _clock_map.find(id);
		if (it == _clock_map.end() || it->second != clock)
		{
			return false;
		}
		std::lock_guard<std::mutex> clock_lock(clock->_lock);
		if (!clock->_updated || clock->_generation != generation)
		{
			return false;
		}
		_clock_enabled_map[id] = true;
	}

	logtt("Update SR : id(%u) NTP(%u/%u) pts(%" PRId64 ") rtp timestamp(%u) extended timestamp (%" PRId64 ")",
		  id, ntp_msw, ntp_lsw, sr_pts, rtcp_timestamp, extended_rtcp_ts);

	return true;
}
