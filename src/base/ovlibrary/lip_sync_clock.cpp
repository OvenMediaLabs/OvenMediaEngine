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
	_clock_map[id] = clock;
	_clock_enabled_map.erase(id);

	return true;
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
		clock->_dts_offset_history.clear();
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

size_t LipSyncClock::GetDtsHistorySize(uint32_t id)
{
	auto clock = GetClock(id);
	if (clock == nullptr)
	{
		return 0;
	}
	std::lock_guard<std::mutex> lock(clock->_lock);
	return clock->_dts_offset_history.size();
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

void LipSyncClock::RecordDtsOffset(Clock &clock, int64_t extended_dts, int64_t chosen_offset, int64_t max_window_ticks)
{
	constexpr size_t kMaxDtsHistoryEntries = 64;
	clock._dts_offset_history[extended_dts] = chosen_offset;
	int64_t newest_dts = clock._dts_offset_history.rbegin()->first;
	while (clock._dts_offset_history.size() > kMaxDtsHistoryEntries ||
		   (clock._dts_offset_history.size() > 1 &&
			(newest_dts - clock._dts_offset_history.begin()->first) > max_window_ticks))
	{
		clock._dts_offset_history.erase(clock._dts_offset_history.begin());
	}
}

int64_t LipSyncClock::EvaluateSrOffset(Clock &clock, int64_t extended_dts, bool allow_reordering, bool record)
{
	constexpr int64_t kMinReorderTickHeadroom = 64;
	int64_t max_window_ticks = static_cast<int64_t>((clock._clock_rate > 0 ? clock._clock_rate : 90000ULL) * 10);

	if (clock._dts_offset_history.empty())
	{
		int64_t offset = clock._latched_startup_sr.has_value()
							 ? clock._latched_startup_sr->sr_offset
							 : clock._target_sr_offset;
		if (record)
		{
			clock._latched_startup_sr.reset();
			RecordDtsOffset(clock, extended_dts, offset, max_window_ticks);
		}
		return offset;
	}

	auto last_it = std::prev(clock._dts_offset_history.end());
	if (extended_dts > last_it->first)
	{
		int64_t step_delta = extended_dts - last_it->first;
		int64_t prev_offset = last_it->second;
		int64_t chosen_offset = clock._target_sr_offset;
		int64_t max_jitter_clamp = static_cast<int64_t>(
			(clock._clock_rate > 0 ? clock._clock_rate : 90000ULL) * kMaxSrJitterClampSeconds);
		bool reset_history = false;
		if (clock._target_sr_offset < prev_offset)
		{
			int64_t diff = prev_offset - clock._target_sr_offset;
			if (diff <= max_jitter_clamp)
			{
				// Bound slew by step_delta / 2 (0 when step_delta == 1) so
				// consecutive 1-tick advances still progress strictly. When
				// out-of-order CTS frames may still arrive inside (last_dts,
				// extended_dts), also preserve integer tick headroom so
				// intermediate reordered frames never collapse onto an anchor.
				int64_t max_step_slew = step_delta / 2;
				if (allow_reordering)
				{
					max_step_slew = (step_delta > kMinReorderTickHeadroom)
										? std::min<int64_t>(max_step_slew, step_delta - kMinReorderTickHeadroom)
										: 0;
				}
				int64_t slew = std::min<int64_t>(diff, max_step_slew);
				chosen_offset = prev_offset - slew;
			}
			else
			{
				reset_history = true;
			}
		}
		else if ((clock._target_sr_offset - prev_offset) > max_jitter_clamp)
		{
			reset_history = true;
		}

		if (record)
		{
			if (reset_history)
			{
				clock._dts_offset_history.clear();
			}
			RecordDtsOffset(clock, extended_dts, chosen_offset, max_window_ticks);
		}
		return chosen_offset;
	}

	// Out-of-order extended_dts within the B-frame reorder window: interpolate
	// in output-DTS space between surrounding already-assigned DTS anchors and
	// clamp strictly inside (out_lo, out_hi) whenever integer slots exist.
	auto upper = clock._dts_offset_history.lower_bound(extended_dts);
	if (upper != clock._dts_offset_history.end() && upper->first == extended_dts)
	{
		return upper->second;
	}
	if (upper == clock._dts_offset_history.begin())
	{
		int64_t chosen_offset = upper->second;
		if (record)
		{
			RecordDtsOffset(clock, extended_dts, chosen_offset, max_window_ticks);
		}
		return chosen_offset;
	}

	auto prev = std::prev(upper);
	int64_t span = upper->first - prev->first;
	int64_t pos = extended_dts - prev->first;
	int64_t out_lo = prev->first + prev->second;
	int64_t out_hi = upper->first + upper->second;
	int64_t out_span = out_hi - out_lo;
	int64_t interp_out = out_lo + ((out_span / span) * pos) + (((out_span % span) * pos) / span);
	if (out_span >= 2)
	{
		interp_out = std::clamp<int64_t>(interp_out, out_lo + 1, out_hi - 1);
	}
	int64_t chosen_offset = interp_out - extended_dts;
	if (record)
	{
		RecordDtsOffset(clock, extended_dts, chosen_offset, max_window_ticks);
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
		// Latch the SR mapping seen during startup origin peeking so concurrent
		// RTCP SR updates before the first buffered frame's CalcPTS() cannot
		// shift the initial offset below the seeded zero-based origin.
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

	int64_t sr_offset = EvaluateSrOffset(*clock, extended_rtp, /*allow_reordering=*/false, /*record=*/false);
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
	if (clock->_first_rtp)
	{
		// Anchor in the shared 32-bit RTP clock space relative to the SR
		// (consuming any latched startup SR snapshot from PeekPTS) so a 32-bit
		// wrap or concurrent SR update between PeekPTS and CalcPTS is exact.
		uint32_t anchor_rtcp_ts = clock->_latched_startup_sr.has_value()
									  ? clock->_latched_startup_sr->rtcp_timestamp
									  : clock->_last_rtcp_timestamp;
		int64_t anchor_extended_rtcp_ts = clock->_latched_startup_sr.has_value()
											  ? clock->_latched_startup_sr->extended_rtcp_timestamp
											  : clock->_extended_rtcp_timestamp;
		int32_t initial_diff = static_cast<int32_t>(rtp_timestamp - anchor_rtcp_ts);
		clock->_extended_rtp_timestamp = anchor_extended_rtcp_ts + initial_diff;
		clock->_last_rtp_timestamp = rtp_timestamp;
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
	}

	int64_t extended_dts = clock->_extended_rtp_timestamp - cts_offset_ticks;
	int64_t sr_offset = EvaluateSrOffset(*clock, extended_dts, allow_non_monotonic_pts, /*record=*/true);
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