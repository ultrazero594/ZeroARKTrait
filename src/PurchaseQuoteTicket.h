#pragma once
// Standalone candidate: not connected to the plugin's purchase path.
// Process-lifetime tombstones bound memory and prevent re-issuance of a QID.
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <utility>

namespace PurchaseQuoteTicket {
struct Identity { int index; int serial; std::wstring eos; };
struct Quote {
    Identity identity;
    std::wstring qid, trait;
    unsigned int id1, id2;
    int tier, price;
    std::uint64_t issued;
};
inline bool Same(const Identity& a, const Identity& b) {
    return a.index == b.index && a.serial == b.serial && a.eos == b.eos;
}
enum class Result { Ok, Invalid, Duplicate, Full, Missing, Consumed, WrongOwner, Expired, PriceChanged };
class Ledger {
    struct Entry { Quote quote; bool consumed; };
    std::mutex mu_;
    std::map<std::wstring, Entry> entries_;
    const std::size_t capacity_;
    const std::uint64_t ttl_;
    const std::size_t perIdentity_;
public:
    explicit Ledger(std::size_t capacity = 4096, std::uint64_t ttl = 30000, std::size_t perIdentity = 32) : capacity_(capacity), ttl_(ttl), perIdentity_(perIdentity) {}
    Result Issue(Quote q) {
        if (q.qid.empty() || q.identity.eos.empty() || q.id1 == 0 || q.trait.empty() || q.tier < 1 || q.tier > 3 || q.price < 0) return Result::Invalid;
        std::lock_guard<std::mutex> lock(mu_);
        if (entries_.find(q.qid) != entries_.end()) return Result::Duplicate;
        if (entries_.size() >= capacity_) return Result::Full;
        std::size_t owned = 0;
        for (const auto& item : entries_) if (Same(item.second.quote.identity, q.identity)) ++owned;
        if (owned >= perIdentity_) return Result::Full;
        auto key = q.qid;
        entries_.emplace(std::move(key), Entry{std::move(q), false});
        return Result::Ok;
    }
    // Validate ownership and expiry, then permanently consume before any charge can be attempted.
    // Caller must revalidate live actor/ownership/distance, recompute price and compare it to quote.price
    // before consumption and again immediately before charge; Result::Ok alone does not authorize charge.
    Result Consume(const std::wstring& qid, const Identity& who, std::uint64_t now, int currentPrice, Quote& out) {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = entries_.find(qid);
        if (it == entries_.end()) return Result::Missing;
        Entry& e = it->second;
        if (!Same(e.quote.identity, who)) return Result::WrongOwner;
        if (e.consumed) return Result::Consumed;
        e.consumed = true;
        if (now < e.quote.issued || now - e.quote.issued >= ttl_) return Result::Expired;
        if (currentPrice < 0 || currentPrice != e.quote.price) return Result::PriceChanged;
        out = e.quote;
        return Result::Ok;
    }
};
}
