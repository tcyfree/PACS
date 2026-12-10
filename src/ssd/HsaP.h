#ifndef HSAP_H
#define HSAP_H

#include <array>
#include <deque>
#include <memory>
#include <random>
#include <unordered_map>
#include <vector>
#include "SSD_Defs.h"
#include "../utils/XMLWriter.h"

namespace SSD_Components
{
	class Address_Mapping_Unit_Page_Level;
	class NVM_Transaction_Flash;
	class NVM_Transaction_Flash_WR;
	class User_Request;

	struct HsaP_Options {
		unsigned int hil_threshold = 32;
		sim_time_type rewrite_min = 10ULL * ONE_SECOND;
		sim_time_type rewrite_max = 1000ULL * ONE_SECOND;
	};

	class HsaP
	{
	public:
		enum class Rewrite_Result { STARTED, BUSY, UNNECESSARY };
		HsaP(Address_Mapping_Unit_Page_Level& mapping, unsigned int seed, HsaP_Options options);
		void Begin_request(const User_Request& request);
		void Record_write(const NVM_Transaction_Flash_WR& transaction);
		void Complete(const NVM_Transaction_Flash& transaction);
		uint64_t Record_aligned_group(unsigned int pages);
		void Record_multiplane_command(bool write);
		void Start_rewrite();
		bool Prepare_rewrite_program(NVM_Transaction_Flash_WR& write);
		void Report_results_in_XML(Utils::XmlWriter& xmlwriter) const;

	private:
		struct History {
			explicit History(stream_id_type stream) : stream(stream) {}
			stream_id_type stream;
			std::vector<LPA_type> pages;
			sim_time_type previous_read = INVALID_TIME;
			double average_lifetime = 0;
			std::size_t next_page = 0;
			bool valid = true, written = false, queued = false;
		};
		struct Active_Request {
			std::shared_ptr<History> history;
			std::size_t pages = 0, remaining = 0, depth = 0;
			sim_time_type first_completion = INVALID_TIME;
			long double completion_sum = 0;
			bool pcwd = false, sampled = false;
		};
		struct Feedback {
			uint64_t requests = 0, depth = 0;
			long double mean_slack_sum = 0;
		};

		void observe_read(const User_Request& request);
		void forget(History& history);
		void update_weight(sim_time_type now);
		void wake_rewrite();

		Address_Mapping_Unit_Page_Level& mapping;
		const HsaP_Options options;
		std::mt19937 random;
		std::unordered_map<const User_Request*, Active_Request> active;
		std::unordered_map<LPA_type, std::shared_ptr<History>> history_by_page;
		std::deque<std::shared_ptr<History>> rewrite_queue;
		std::array<Feedback, 2> feedback{};
		double cwdp_weight = 0.5, learning_rate = 0.1;
		sim_time_type feedback_start = 0;
		std::size_t active_writes = 0;
		bool rewrite_event_pending = false, rewrite_active = false;
		uint64_t reads = 0, light_writes = 0, hybrid_writes = 0, pcwd_writes = 0, weight_updates = 0;
		uint64_t aligned_groups = 0, aligned_pages = 0, multiplane_reads = 0, multiplane_programs = 0;
		uint64_t rewrite_triggers = 0, rewrite_reads = 0, rewrite_programs = 0;
	};
}

#endif
