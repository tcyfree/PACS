#include "DLV_Diagnostics.h"
#include "User_Request.h"
#include <algorithm>
#include <stdexcept>

namespace SSD_Components {
DLV_Diagnostics* DLV_Diagnostics::current = nullptr;
DLV_Diagnostics::~DLV_Diagnostics()
{
	if (current == this) current = nullptr;
}

static uint32_t command_key(uint16_t stream, uint16_t cid)
{
	return (uint32_t(stream) << 16) | cid;
}

void DLV_Diagnostics::Command::stamp(Stage stage, sim_time_type now)
{
	if (stage != next || (stage != Submit && now < at[stage-1]))
		throw std::logic_error("DLV diagnostics: inconsistent NVMe timestamps");
	at[stage] = now;
	next = static_cast<Stage>(stage + 1);
}

void DLV_Diagnostics::integrate(sim_time_type now)
{
	area += depth * (now - last);
	last = now;
}

void DLV_Diagnostics::submit(uint16_t stream, uint16_t cid, bool write, sim_time_type now)
{
	auto key = command_key(stream, cid);
	auto& cmd = commands[key];
	cmd.stamp(Submit, now);
	cmd.write = write;
	queues[stream].push_back(key);
	integrate(now);
	peak = std::max(peak, ++depth);
}

void DLV_Diagnostics::fetch(uint16_t stream, sim_time_type now)
{
	auto& queue = queues.at(stream);
	if (queue.empty()) throw std::logic_error("DLV diagnostics: empty SQ");
	auto& cmd = commands.at(queue.front());
	cmd.stamp(Fetch, now);
	all_wait += now - cmd.at[Submit];
	queue.pop_front();
	integrate(now);
	--depth;
}

void DLV_Diagnostics::mark(const User_Request& request, Stage stage, sim_time_type now)
{
	auto cid = static_cast<const Submission_Queue_Entry*>(request.IO_command_info)->Command_Identifier;
	auto& cmd = commands.at(command_key(request.Stream_id, cid));
	if (cmd.write != (request.Type == UserRequestType::WRITE))
		throw std::logic_error("DLV diagnostics: command type mismatch");
	cmd.stamp(stage, now);
}

void DLV_Diagnostics::finish(uint16_t stream, uint16_t cid, sim_time_type now)
{
	auto key = command_key(stream, cid);
	auto& cmd = commands.at(key);
	cmd.stamp(HostDone, now);
	if (cmd.write) {
		++writes;
		response += now - cmd.at[Submit];
		for (int i = Fetch; i <= HostDone; ++i) totals[i] += cmd.at[i] - cmd.at[i-1];
	}
	commands.erase(key);
}

// For a nonempty scheduler queue, time from each resource notification to
// the first scheduling pass. This is event lag, not additive request delay.
void DLV_Diagnostics::release(Release kind, sim_time_type now)
{
	auto& lag = lags[kind];
	if (!lag.pending) lag.first = now;
	lag.sum += lag.pending * (now - lag.last);
	lag.last = now;
	++lag.pending;
	++lag.events;
}

void DLV_Diagnostics::rescan(sim_time_type now)
{
	for (auto& lag : lags) {
		if (!lag.pending) continue;
		lag.sum += (now - lag.last) * lag.pending;
		lag.max = std::max(lag.max, now - lag.first);
		if (now > lag.first) ++lag.delayed;
		lag.pending = 0;
	}
}

void DLV_Diagnostics::report(Utils::XmlWriter& xml, sim_time_type now) const
{
	auto put = [&](std::string key, uint64_t value) { xml.Write_attribute_string(key, std::to_string(value)); };
	put("NVMe_Writes", writes);
	put("NVMe_Outstanding", commands.size());
	put("SQ_Depth_End", depth);
	put("SQ_Depth_Peak", peak);
	put("SQ_Depth_Integral_ns", area);
	put("SQ_All_Wait_ns", all_wait);
	put("Observation_ns", now);
	put("Write_Response_ns", response);
	const char* names[] = {"", "SQ_Wait_ns", "Fetch_To_Enqueue_ns", "Scheduler_ns",
		"Dispatch_To_Device_ns", "Device_To_Host_ns"};
	for (int i = Fetch; i <= HostDone; ++i) put(names[i], totals[i]);
	const char* categories[] = {"Active", "Mapping", "Erase"};
	for (int i = 0; i < ReleaseCount; ++i) {
		const auto& lag = lags[i];
		std::string prefix = std::string(categories[i]) + "_Release_";
		put(prefix+"Events", lag.events);
		put(prefix+"Pending", lag.pending);
		put(prefix+"Delayed_Scans", lag.delayed);
		put(prefix+"Lag_ns", lag.sum);
		put(prefix+"Max_ns", lag.max);
	}
}
}
