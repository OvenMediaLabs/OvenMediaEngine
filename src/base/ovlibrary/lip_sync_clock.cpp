#include "lip_sync_clock.h"

#include <algorithm>
#include <cmath>

#include "base/ovlibrary/clock.h"

#define OV_LOG_TAG "LipSyncClock"

namespace
{
// Keep 1 hour of positive headroom before the first SR so pre-SR RTP frames
// whose timestamps precede the first SR never clamp to zero.
constexpr uint64_t kNtpOriginHeadroomQ32 = 3600ULL << 32;
constexpr int64_t kMaxSrJitterClampSeconds = 5;

int64_t ConvertNtpDeltaToTicks(uint64_t ntp_q32, uint64_t origin_q32, uint64_t clock_rate, double timebase)
{
	bool negative = (ntp_q32 < origin_q32);
	uint64_t abs_delta_q32 = negative ? (origin_q32 - ntp_q32) : (ntp_q32 - origin_q32);
	int64_t ticks = 0;
	if (clock_rate > 0)
	{
		uint64_t sec = abs_delta_q32 >> 32;
		uint64_t frac = abs_delta_q32 & 0xFFFFFFFFULL;
		ticks = static_cast<int64_t>(sec * clock_rate + ((frac * clock_rate + (1ULL << 31)) >> 32));
	}
	else
	{
		double sec = static_cast<double>(abs_delta_q32) / 4294967296.0;
		ticks = static_cast<int64_t>(std::llround(sec / timebase));
	}

	return negative ? -ticks : ticks;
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
		extended_rtp = clock->_extended_rtp_timestamp + std::max<int32_t>(0, rtp_delta);
	}

	int64_t pts = std::max<int64_t>(0, clock->_sr_pts + (extended_rtp - clock->_extended_rtcp_timestamp));
	if (clock->_has_last_pts && pts < clock->_last_pts)
	{
		int64_t max_jitter_clamp = static_cast<int64_t>(
			(clock->_clock_rate > 0 ? clock->_clock_rate : 90000ULL) * kMaxSrJitterClampSeconds);
		if ((clock->_last_pts - pts) <= max_jitter_clamp)
		{
			pts = clock->_last_pts;
		}
	}

	return static_cast<uint64_t>(pts);
}

std::optional<uint64_t> LipSyncClock::CalcPTS(uint32_t id, uint32_t rtp_timestamp)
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
		// Anchor in the shared 32-bit RTP clock space relative to the SR so a
		// 32-bit wrap between SR and the first RTP packet is handled cleanly.
		int32_t initial_diff = static_cast<int32_t>(rtp_timestamp - clock->_last_rtcp_timestamp);
		clock->_extended_rtp_timestamp = clock->_extended_rtcp_timestamp + initial_diff;
		clock->_last_rtp_timestamp = rtp_timestamp;
		clock->_first_rtp = false;
	}
	else
	{
		delta = static_cast<int32_t>(rtp_timestamp - clock->_last_rtp_timestamp);
		if (delta >= 0)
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

	int64_t pts = std::max<int64_t>(0, clock->_sr_pts + (clock->_extended_rtp_timestamp - clock->_extended_rtcp_timestamp));

	if (clock->_has_last_pts && pts < clock->_last_pts)
	{
		int64_t max_jitter_clamp = static_cast<int64_t>(
			(clock->_clock_rate > 0 ? clock->_clock_rate : 90000ULL) * kMaxSrJitterClampSeconds);
		if ((clock->_last_pts - pts) <= max_jitter_clamp)
		{
			pts = clock->_last_pts;
		}
	}

	clock->_last_pts = pts;
	clock->_has_last_pts = true;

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

	uint64_t ntp_q32 = (static_cast<uint64_t>(ntp_msw) << 32) | static_cast<uint64_t>(ntp_lsw);
	uint64_t ntp_origin_q32 = 0;
	{
		std::lock_guard<std::shared_mutex> map_lock(_map_lock);
		if (_has_ntp_origin == false)
		{
			_ntp_origin_q32 = (ntp_q32 > kNtpOriginHeadroomQ32) ? (ntp_q32 - kNtpOriginHeadroomQ32) : 0ULL;
			_has_ntp_origin = true;
		}
		ntp_origin_q32 = _ntp_origin_q32;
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
	clock->_sr_pts = ConvertNtpDeltaToTicks(ntp_q32, ntp_origin_q32, clock->_clock_rate, clock->_timebase);
	clock->_updated = true;

	logtt("Update SR : id(%u) NTP(%u/%u) pts(%" PRId64 ") rtp timestamp(%u) extended timestamp (%" PRId64 ")",
		  id, ntp_msw, ntp_lsw, clock->_sr_pts, rtcp_timestamp, clock->_extended_rtcp_timestamp);

	return true;
}