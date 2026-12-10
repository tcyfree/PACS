#include "HsaP.h"

#include <algorithm>
#include <cmath>
#include <unordered_set>
#include "Address_Mapping_Unit_Page_Level.h"

namespace SSD_Components
{
	namespace {
		constexpr sim_time_type feedback_interval = 10000000ULL;
		constexpr double difference_threshold = 0.05;
		constexpr double lifetime_discount = 0.8;
	}

	HsaP::HsaP(Address_Mapping_Unit_Page_Level& mapping, unsigned int seed, HsaP_Options options)
		: mapping(mapping), options(options), random(seed)
	{
	}

	void HsaP::Begin_request(const User_Request& request)
	{
		update_weight(Simulator->Time());
		auto& sample = active[&request];
		sample.pages = sample.remaining = request.Transaction_list.size();
		sample.depth = active.size();
		if (request.Type == UserRequestType::READ) {
			++reads;
			observe_read(request);
			return;
		}

		sample.sampled = ++active_writes >= options.hil_threshold;
		if (sample.sampled) {
			++hybrid_writes;
			sample.pcwd = std::generate_canonical<double, 32>(random) > cwdp_weight;
		} else {
			++light_writes;
		}
		if (sample.pcwd) {
			++pcwd_writes;
			sample.history = std::make_shared<History>(request.Stream_id);
			for (auto* transaction : request.Transaction_list) {
				static_cast<NVM_Transaction_Flash_WR*>(transaction)->HsaP_pcwd = true;
			}
		}
	}

	void HsaP::Record_write(const NVM_Transaction_Flash_WR& transaction)
	{
		const auto key = LPN_TO_UNIQUE_KEY(transaction.Stream_id, transaction.LPA);
		const auto previous = history_by_page.find(key);
		if (previous != history_by_page.end()) {
			const auto history = previous->second;
			forget(*history);
		}
		const auto request = active.find(transaction.UserIORequest);
		if (request == active.end()) return;
		const auto& history = request->second.history;
		if (history && history->valid) {
			history->pages.push_back(transaction.LPA);
			history_by_page.emplace(key, history);
		}
	}

	void HsaP::forget(History& history)
	{
		for (const auto lpa : history.pages) history_by_page.erase(LPN_TO_UNIQUE_KEY(history.stream, lpa));
		history.valid = false;
	}

	void HsaP::observe_read(const User_Request& request)
	{
		const auto now = Simulator->Time();
		std::unordered_set<const History*> seen;
		for (const auto* transaction : request.Transaction_list) {
			const auto* read = static_cast<const NVM_Transaction_Flash*>(transaction);
			const auto entry = history_by_page.find(LPN_TO_UNIQUE_KEY(read->Stream_id, read->LPA));
			if (entry == history_by_page.end()) continue;
			auto& history = *entry->second;
			if (!history.written || history.queued || !seen.insert(&history).second) continue;
			const auto previous = history.previous_read;
			history.previous_read = now;
			if (previous == INVALID_TIME) continue;
			history.average_lifetime = (now - previous) * lifetime_discount
				+ history.average_lifetime * (1 - lifetime_discount);
			if (history.average_lifetime >= options.rewrite_min && history.average_lifetime <= options.rewrite_max) {
				history.queued = true;
				++rewrite_triggers;
				rewrite_queue.push_back(entry->second);
			}
		}
		wake_rewrite();
	}

	void HsaP::update_weight(sim_time_type now)
	{
		if (now - feedback_start < feedback_interval) return;
		feedback_start = now - now % feedback_interval;
		const auto& cwdp = feedback[0];
		const auto& pcwd = feedback[1];
		if (cwdp.requests && pcwd.requests) {
			const auto depth = double(cwdp.depth + pcwd.depth) / (cwdp.requests + pcwd.requests);
			const auto cwdp_cost = double(cwdp.mean_slack_sum / cwdp.requests) / (depth * 1e6);
			const auto pcwd_cost = double(pcwd.mean_slack_sum / pcwd.requests) / (depth * 1e6);
			const auto difference = std::abs(cwdp_cost - pcwd_cost);
			if (difference > difference_threshold * std::min(cwdp_cost, pcwd_cost)) {
				const auto reward = learning_rate * std::log1p(difference);
				// Define the two weights as complements. Add the reward to the
				// better policy and normalize by the sum of the two weights.
				cwdp_weight = (cwdp_weight + (cwdp_cost < pcwd_cost ? reward : 0)) / (1 + reward);
				learning_rate *= 0.98;
				++weight_updates;
			}
		}
		feedback = {};
	}

	void HsaP::Complete(const NVM_Transaction_Flash& transaction)
	{
		if (transaction.Source == Transaction_Source_Type::HSAP_REWRITE) {
			mapping.complete_hsap_rewrite(transaction);
			if (transaction.Type == Transaction_Type::READ) {
				++rewrite_reads;
			} else {
				++rewrite_programs;
				rewrite_active = false;
			}
		} else if (transaction.Source == Transaction_Source_Type::USERIO && transaction.UserIORequest
			&& !(transaction.Type == Transaction_Type::READ && static_cast<const NVM_Transaction_Flash_RD&>(transaction).RelatedWrite)) {
			const auto entry = active.find(transaction.UserIORequest);
			if (entry != active.end()) {
				auto& sample = entry->second;
				const auto now = Simulator->Time();
				update_weight(now);
				sample.first_completion = std::min(sample.first_completion, now);
				sample.completion_sum += now - sample.first_completion;
				if (--sample.remaining == 0) {
					if (sample.sampled) {
						auto& f = feedback[sample.pcwd];
						++f.requests;
						f.depth += sample.depth;
						f.mean_slack_sum += (now - sample.first_completion) - sample.completion_sum / sample.pages;
					}
					if (sample.history) sample.history->written = true;
					active_writes -= transaction.Type == Transaction_Type::WRITE;
					active.erase(entry);
				}
			}
		}
		wake_rewrite();
	}

	uint64_t HsaP::Record_aligned_group(unsigned int pages)
	{
		aligned_pages += pages;
		return ++aligned_groups;
	}

	void HsaP::Record_multiplane_command(bool write)
	{
		++(write ? multiplane_programs : multiplane_reads);
	}

	void HsaP::wake_rewrite()
	{
		if (!rewrite_active && !rewrite_event_pending && !rewrite_queue.empty()) {
			rewrite_event_pending = true;
			Simulator->Register_sim_event(Simulator->Time(), &mapping);
		}
	}

	void HsaP::Start_rewrite()
	{
		rewrite_event_pending = false;
		if (rewrite_active) return;
		for (std::size_t i = rewrite_queue.size(); i > 0; --i) {
			auto history = rewrite_queue.front();
			rewrite_queue.pop_front();
			if (!history->valid) continue;
			while (history->next_page < history->pages.size()) {
				const auto result = mapping.start_hsap_rewrite(history->stream, history->pages[history->next_page]);
				if (result == Rewrite_Result::BUSY) break;
				++history->next_page;
				if (result == Rewrite_Result::STARTED) {
					rewrite_active = true;
					rewrite_queue.push_front(std::move(history));
					return;
				}
			}
			if (history->next_page == history->pages.size()) {
				forget(*history);
			} else {
				rewrite_queue.push_back(std::move(history));
			}
		}
	}

	bool HsaP::Prepare_rewrite_program(NVM_Transaction_Flash_WR& write)
	{
		return mapping.prepare_hsap_rewrite_program(write);
	}

	void HsaP::Report_results_in_XML(Utils::XmlWriter& xmlwriter) const
	{
		xmlwriter.Write_open_tag("HsaP");
		xmlwriter.Write_attribute_string("HIL_Threshold", std::to_string(options.hil_threshold));
		xmlwriter.Write_attribute_string("Rewrite_Min_ns", std::to_string(options.rewrite_min));
		xmlwriter.Write_attribute_string("Rewrite_Max_ns", std::to_string(options.rewrite_max));
		xmlwriter.Write_attribute_string("CWDP_Weight", std::to_string(cwdp_weight));
		xmlwriter.Write_attribute_string("Weight_Updates", std::to_string(weight_updates));
		xmlwriter.Write_attribute_string("Read_Requests", std::to_string(reads));
		xmlwriter.Write_attribute_string("Light_CWDP_Writes", std::to_string(light_writes));
		xmlwriter.Write_attribute_string("Hybrid_Writes", std::to_string(hybrid_writes));
		xmlwriter.Write_attribute_string("PCWD_Writes", std::to_string(pcwd_writes));
		xmlwriter.Write_attribute_string("Aligned_Groups", std::to_string(aligned_groups));
		xmlwriter.Write_attribute_string("Aligned_Pages", std::to_string(aligned_pages));
		xmlwriter.Write_attribute_string("Multiplane_Reads", std::to_string(multiplane_reads));
		xmlwriter.Write_attribute_string("Multiplane_Programs", std::to_string(multiplane_programs));
		xmlwriter.Write_attribute_string("Rewrite_Triggers", std::to_string(rewrite_triggers));
		xmlwriter.Write_attribute_string("Rewrite_Read_Pages", std::to_string(rewrite_reads));
		xmlwriter.Write_attribute_string("Rewritten_Pages", std::to_string(rewrite_programs));
		xmlwriter.Write_attribute_string("Pending_Rewrites_At_End", std::to_string(rewrite_queue.size()));
		xmlwriter.Write_attribute_string("Outstanding_Requests_At_End", std::to_string(active.size()));
		xmlwriter.Write_close_tag();
	}
}
