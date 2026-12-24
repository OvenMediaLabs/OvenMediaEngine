#pragma once

#include "base/ovlibrary/ovlibrary.h"

class LipSyncClock
{
public:
	LipSyncClock() = default;

	bool RegisterRtpClock(uint32_t id, double timebase);

	std::optional<uint64_t> CalcPTS(uint32_t id, uint32_t rtp_timestamp);
	std::optional<uint64_t> PeekPTS(uint32_t id, uint32_t rtp_timestamp);
	bool UpdateSenderReportTime(uint32_t id, uint32_t ntp_msw, uint32_t ntp_lsw, uint32_t rtcp_timestamp);

	bool IsEnabled();

private:
	struct Clock
	{
		std::mutex   _lock;
		bool         _updated = false;
		bool         _first_sr = true;
		bool         _first_rtp = true;
		bool         _has_last_pts = false;
		double       _timebase = 0.0;
		uint64_t     _clock_rate = 0;
		uint32_t     _last_rtcp_timestamp = 0;
		int64_t      _extended_rtcp_timestamp = 0;
		int64_t      _sr_pts = 0;  // NTP delta from shared origin converted to track ticks
		uint32_t     _last_rtp_timestamp = 0;
		int64_t      _extended_rtp_timestamp = 0;
		int64_t      _last_pts = 0;
	};

	std::shared_mutex _map_lock;
	bool _has_ntp_origin = false;
	uint64_t _ntp_origin_q32 = 0;
	// Id, Clock
	std::map<uint32_t, std::shared_ptr<Clock>> _clock_map;
	std::map<uint32_t, bool> _clock_enabled_map;

	std::shared_ptr<Clock> GetClock(uint32_t id);
};