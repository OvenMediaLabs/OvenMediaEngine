#pragma once

#include "base/ovlibrary/ovlibrary.h"

class LipSyncClock
{
public:
	LipSyncClock() = default;

	bool RegisterRtpClock(uint32_t id, double timebase);
	void Reset();
	void Clear();

	std::optional<uint64_t> CalcPTS(uint32_t id, uint32_t rtp_timestamp,
									int64_t cts_offset_ticks = 0,
									bool allow_non_monotonic_pts = false);
	std::optional<uint64_t> PeekPTS(uint32_t id, uint32_t rtp_timestamp);
	bool UpdateSenderReportTime(uint32_t id, uint32_t ntp_msw, uint32_t ntp_lsw, uint32_t rtcp_timestamp);

	bool IsEnabled();
	size_t GetDtsHistorySize(uint32_t id);

private:
	struct SrSnapshot
	{
		uint32_t rtcp_timestamp = 0;
		int64_t extended_rtcp_timestamp = 0;
		int64_t sr_offset = 0;
	};

	struct Clock
	{
		std::mutex   _lock;
		uint64_t     _generation = 0;
		bool         _updated = false;
		bool         _first_sr = true;
		bool         _first_rtp = true;
		double       _timebase = 0.0;
		uint64_t     _clock_rate = 0;
		uint32_t     _last_rtcp_timestamp = 0;
		int64_t      _extended_rtcp_timestamp = 0;
		int64_t      _target_sr_offset = 0;  // sr_ntp_ticks - _extended_rtcp_timestamp
		std::optional<SrSnapshot> _latched_startup_sr;
		uint32_t     _last_rtp_timestamp = 0;
		int64_t      _extended_rtp_timestamp = 0;
		// Bounded history of (extended_dts -> applied_sr_offset) across the
		// active B-frame reorder window so out-of-order frames keep monotonic
		// DTS even when multiple SRs arrive mid-GOP.
		std::map<int64_t, int64_t> _dts_offset_history;
	};

	static void RecordDtsOffset(Clock &clock, int64_t extended_dts, int64_t chosen_offset, int64_t max_window_ticks);
	static int64_t EvaluateSrOffset(Clock &clock, int64_t extended_dts, bool allow_reordering, bool record);

	std::shared_mutex _map_lock;
	// Id, Clock
	std::map<uint32_t, std::shared_ptr<Clock>> _clock_map;
	std::map<uint32_t, bool> _clock_enabled_map;

	std::shared_ptr<Clock> GetClock(uint32_t id);
};