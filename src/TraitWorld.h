#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

// Server game thread only. Do not use camera targets, last riders or display names as identity.
namespace TraitWorld {
constexpr double MaxPanelRangeCm = 1000.0;
inline double PanelRange(double configured) {
    return std::isfinite(configured) && configured > 0 ? (std::min)(configured, MaxPanelRangeCm) : 0;
}
struct Player {
    AShooterCharacter* survivor = nullptr;
    APawn* origin = nullptr;
    std::uint64_t id = 0;
};
inline Player Resolve(AShooterPlayerController* pc) {
    if (!pc || !Globals::IsInGameThread()) return {};
    auto* pawn = pc->PawnField().Get();
    if (!pawn || pawn->ControllerField().Get() != pc) return {};
    auto* ch = pc->GetPlayerCharacter();
    bool derive = false;
    if (pawn != ch) {
        if (!pawn->IsA(APrimalDinoCharacter::StaticClass())) return {};
        auto* mount = static_cast<APrimalDinoCharacter*>(pawn);
        if (mount->IsDeadOrDying()) return {};
        auto* rider = mount->RiderField().Get();
        if (!rider || (ch && ch != rider) || rider->RidingDinoField().Get() != mount) return {};
        // The survivor may be unpossessed. Never accept another controller.
        auto* direct = rider->ControllerField().Get();
        if (direct && direct != pc) return {};
        derive = ch == nullptr;
        ch = rider;
    }
    if (!ch || ch->IsDeadOrDying()) return {};
    auto* data = ch->GetPlayerData();
    auto* record = data ? data->MyDataField() : nullptr;
    auto id = record ? static_cast<std::uint64_t>(record->PlayerDataIDField()) : 0;
    const auto linked = static_cast<std::uint64_t>(ch->LinkedPlayerDataIDField());
    if (pawn != ch) {
        // A disassociated rider can temporarily have no PlayerData. Require two independent
        // server-side identifiers in that case; never borrow IDs from a previous rider.
        const auto controllerId = static_cast<std::uint64_t>(pc->MyPlayerDataStructField().PlayerDataIDField());
        if (!id && !record && linked && linked == controllerId) id=linked;
        if ((derive || controllerId) && controllerId!=id) return {};
    }
    if (!id || (linked && linked != id)) return {};
    return {ch, pawn, id};
}
inline bool Location(AActor* actor, FVector& pos) {
    USceneComponent* root = actor ? actor->RootComponentField() : nullptr;
    if (!root) return false;
    pos = root->ComponentToWorldField().GetLocation();
    return std::isfinite(pos.X) && std::isfinite(pos.Y) && std::isfinite(pos.Z);
}
inline bool Measured(const FVector& a, AActor* actor, double radius, double& squared) {
    FVector b{};
    if (!(radius > 0) || !std::isfinite(radius) || !Location(actor,b)) return false;
    const double x = a.X-b.X, y = a.Y-b.Y, z = a.Z-b.Z;
    squared = x*x + y*y + z*z;
    return std::isfinite(squared) && squared <= radius*radius;
}
inline bool Candidate(int team, APrimalDinoCharacter* target) {
    return team && target && target->TamingTeamIDField() == team &&
        target->MyCharacterStatusComponentField() && !target->IsDeadOrDying() && target->BPIsTamed();
}
inline bool InPanel(AShooterPlayerController* pc, APrimalDinoCharacter* target, double configured) {
    auto who = Resolve(pc);
    FVector pos{};
    double squared = 0;
    return who.id && Location(who.origin,pos) && Measured(pos,target,PanelRange(configured),squared)
        && Candidate(pc->TargetingTeamField(),target);
}
struct Hit {
    APrimalDinoCharacter* dino;
    double squared;
    unsigned int a,b;
    bool operator<(const Hit& rhs) const {
        if (squared != rhs.squared) return squared < rhs.squared;
        if (a != rhs.a) return a < rhs.a;
        return b < rhs.b;
    }
};
// Only the nearest limit actors need strings, localization, levels and traits.
class Nearest {
    std::size_t limit;
    std::vector<Hit> hits;
    int total = 0;
public:
    explicit Nearest(std::size_t capacity) : limit(capacity) { hits.reserve((std::min)(limit,std::size_t(128))); }
    void Consider(APrimalDinoCharacter* dino,double d2) {
        ++total;
        if (!limit || (hits.size()==limit && d2>hits.front().squared)) return;
        const Hit item{dino,d2,dino->DinoID1Field(),dino->DinoID2Field()};
        if (hits.size()==limit) {
            if (!(item<hits.front())) return;
            std::pop_heap(hits.begin(),hits.end());
            hits.pop_back();
        }
        hits.push_back(item);
        std::push_heap(hits.begin(),hits.end());
    }
    int Count() const {return total;}
    const std::vector<Hit>& Sorted() {std::sort_heap(hits.begin(),hits.end());return hits;}
};
}
