#pragma once
#include <cstdint>
#include <vector>

// A batch is local to PumpQuoteUi. Keep only the requested keys and weak actor serials.
// Never use it for confirmation, debiting, delivery or legacy ownership checks.
namespace TraitWorld {
class QuoteBatch {
    struct Entry {
        unsigned int a, b;
        FWeakObjectPtr object{};
        bool seen = false, duplicate = false;
    };
    std::vector<Entry> keys;
    bool loaded = false;
    Entry* Find(unsigned int a, unsigned int b) {
        for (auto& e : keys) if (e.a==a && e.b==b) return &e;
        return nullptr;
    }
public:
    void Want(unsigned int a,unsigned int b) {
        if (a && !loaded && !Find(a,b)) keys.push_back(Entry{a,b});
    }
    void Observe(APrimalDinoCharacter* d) {
        if (!d) return;
        const auto a = d->DinoID1Field();
        for (auto& e:keys) {
            if (e.a != a || e.b != d->DinoID2Field()) continue;
            if (e.seen) e.duplicate=true;
            else { e.object=d; e.seen=true; }
            return;
        }
    }
    template<class Fill>
    APrimalDinoCharacter* Get(unsigned int a, unsigned int b, bool& duplicate, Fill&& fill) {
        duplicate=false;
        auto* e=Find(a,b);
        if (!e) return nullptr;
        if (!loaded) { loaded=true; fill(*this); }
        duplicate=e->duplicate;
        if (duplicate || !e->seen) return nullptr;
        auto* d=static_cast<APrimalDinoCharacter*>(e->object.Get());
        return d && d->DinoID1Field()==a && d->DinoID2Field()==b ? d : nullptr;
    }
};
}
