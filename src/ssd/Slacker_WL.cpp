#include "TSU_Priority_OutOfOrder.h"
#include "NVM_Transaction_Flash_RD.h"
#include "NVM_Transaction_Flash_WR.h"
#include <unordered_map>
#include <iterator>

namespace SSD_Components {
namespace {
using Tx = NVM_Transaction_Flash;
bool eligible(const Tx& t)
{
    if (t.Source != Transaction_Source_Type::USERIO || !t.UserIORequest) return false;
    if (t.Type == Transaction_Type::READ)
        return !static_cast<const NVM_Transaction_Flash_RD&>(t).RelatedWrite;
    return t.Type == Transaction_Type::WRITE && !static_cast<const NVM_Transaction_Flash_WR&>(t).RelatedRead;
}

bool barrier(const Tx& incoming, const Tx& older)
{
    if (!eligible(older) || incoming.UserIORequest == older.UserIORequest ||
        (incoming.Stream_id == older.Stream_id && incoming.LPA == older.LPA)) return true;
    const auto& a = incoming.Address;
    const auto& b = older.Address;
    // Preserve page programming order within a physical block.
    return incoming.Type == Transaction_Type::WRITE && a.DieID == b.DieID &&
           a.PlaneID == b.PlaneID && a.BlockID == b.BlockID;
}
}

// Slacker §4.1 Rbyp/Wbyp. The PHY already includes every submitted transaction
// in its per-die estimate. Remove work behind our insertion point, not our own.
void TSU_Priority_OutOfOrder::schedule_slacker_batch()
{
    auto service = [&](const Tx& t) -> sim_time_type {
        const auto& a = t.Address;
        const auto bytes = t.Data_and_metadata_size_in_byte;
        if (t.Type == Transaction_Type::READ) {
            auto read = _NVMController->Estimate_pacs_read(a, bytes, false);
            return read.command + read.execution + read.data_out;
        }
        return _NVMController->Estimate_pacs_write_transfer(a.ChannelID, bytes)
            + _NVMController->Estimate_pacs_page_program(a, false);
    };
    struct Entry {
        Tx* tx;
        Flash_Transaction_Queue* queue;
        Flash_Transaction_Queue::iterator pos;
        sim_time_type cost, finish;
    };
    std::vector<Entry> batch;
    std::unordered_map<Flash_Transaction_Queue*, Flash_Transaction_Queue::iterator> tails;
    std::unordered_map<User_Request*, sim_time_type> peaks;
    std::unordered_map<size_t, sim_time_type> later;
    for (auto it = transaction_receive_slots.rbegin(); it != transaction_receive_slots.rend(); ++it) {
        auto* t = *it;
        if (t->Source != Transaction_Source_Type::USERIO && t->Source != Transaction_Source_Type::CACHE) continue;
        const auto& a = t->Address;
        const auto priority = t->Priority_class == IO_Flow_Priority_Class::UNDEFINED ?
            IO_Flow_Priority_Class::HIGH : t->Priority_class;
        auto queues = t->Type == Transaction_Type::READ ? UserReadTRQueue : UserWriteTRQueue;
        auto& q = queues[a.ChannelID][a.ChipID][priority];
        auto& cursor = tails.emplace(&q, q.end()).first->second;
        if (cursor == q.begin()) throw std::logic_error("Slacker empty queue");
        --cursor;
        if (*cursor != t) throw std::logic_error("Slacker queue tail mismatch");
        const auto cost = service(*t);
        auto& suffix = later[(a.ChannelID * chip_no_per_channel + a.ChipID) * die_no_per_chip + a.DieID];
        if (eligible(*t)) {
            auto ready = _NVMController->Estimate_pacs_die_ready(a, false);
            auto bus = _NVMController->Estimate_pacs_channel_ready(a.ChannelID);
            batch.push_back({t, &q, cursor, cost, sim_time_type(std::max<double>(cost, ready - suffix)) + bus});
        }
        suffix += cost;
    }
    for (auto it = batch.rbegin(); it != batch.rend(); ++it) {
        auto& e = *it;
        auto& q = *e.queue;
        auto* t = e.tx;
        const bool read = t->Type == Transaction_Type::READ;
        ++(read ? slack_reads : slack_writes);
        auto pos = e.pos;
        while (pos != q.begin()) {
            auto* older = *std::prev(pos);
            if (older->slacker_budget <= e.cost || barrier(*t, *older)) break;
            older->slacker_budget -= e.cost;
            slack_spent += e.cost;
            ++(read ? read_bypasses : write_bypasses);
            if (older->Address.DieID == t->Address.DieID)
                e.finish -= std::min(e.finish - e.cost, service(*older));
            --pos;
        }
        // splice preserves iterator validity and avoids double-counting queue arrivals.
        if (pos != e.pos) q.splice(pos, q, e.pos);
        auto& peak = peaks[t->UserIORequest];
        peak = std::max(peak, e.finish);
    }
    for (auto& e : batch) {
        e.tx->slacker_budget = peaks.at(e.tx->UserIORequest) - e.finish;
        if (e.tx->slacker_budget) ++slack_positive;
    }
}
}
