// ============================================================================
//  ZeroARKTrait -- ASA (ARK: Survival Ascended) server plugin
//  Purpose: add / remove / list Gene Traits on ANY dino (no species or age limit),
//           plus list every gene trait it carries.
//
//  Why it works (from the AsaApi SDK headers):
//    - UGeneTraitDefinitions::GeneTraits_AddInstanceOfGeneTraitIfPossible(
//          UObject* TargetToEvaluate, FName TraitName, int TraitTier, FString* FailReason) -> bool
//      also: GeneTraits_RemoveInstanceOfGeneTraitIfItExists
//            GeneTraits_GetCountOfGeneTraitStacksThisCreatureHas
//            GeneTraits_GetMaxAllowedTraitsForThisCreature
//      the instance comes from UPrimalGameData::GeneTraits_Definitions (take its CDO --
//      same pattern the SDK itself uses for MinimapData)
//    - APrimalDinoCharacter::GeneTraitsField() -> TArray<FName>   (read a dino's traits)
//
//  Threading: RCON / console callbacks are NOT guaranteed to run on the game
//  thread, so callbacks only parse + enqueue + ack. All engine calls happen in a
//  1-second game-thread timer (Tick).
//
//  Commands (registered on BOTH tables: console and RCON):
//    TraitAdd  <player> <trait> [tier]        add one trait to the nearest dino
//    TraitDel  <player> <trait>               remove one trait instance
//    TraitList <player>                       print that dino's trait list
//    TraitHelp                                usage
//
//  Install: ARK\ShooterGame\Binaries\Win64\ArkApi\Plugins\ZeroARKTrait\
//             ZeroARKTrait.dll   (dll name must equal folder name)
//             PluginInfo.json
//
//  Build: MSVC x64 / Release, static CRT (/MT), link extern\AsaApi\out_lib\AsaApi.lib
// ============================================================================

#include "API/ARK/Ark.h"
#include "UiLedgerIntent.h"
#include "DbAutoCreatePolicy.h"
#include <bcrypt.h>
#include "UiDurableAppend.h"
#include "UiOrderJournal.h"
#include "TargetGuardJournal.h"
#include "UiTargetAdmission.h"
#include "UiPurchaseProtocol.h"
#include "UiLegacyGate.h"
#include "UiTransaction.h"
#include "UiPurchaseReceipt.h"
#include "UiPlayerIdentity.h"
#include "UiDbAffected.h"
#include "UiFilePoints.h"
#include "UiAsyncBridge.h"
#pragma comment(lib, "bcrypt.lib")
#include "IApiUtils.h"
#include "ICommands.h"
#include "IHooks.h"          // v1.24.3：照 HLNA 注册 SpawnedPawnFor hook
#include <chrono>

// 极简 MySQL 客户端（自己读点数用）
//   只依赖 ws2_32 + bcrypt（都是 Windows 系统库）⇒ 不违反"不要第三方依赖"
//   先例：ArkShop.dll 的依赖表里也只有 WS2_32.dll，它就是这么干的
#include "MiniMysql.h"
#include "BuffIconProtocol.h"
#include "TraitWorld.h"
#include "QuoteBatch.h"
#include "ShopSession.h"
#include <set>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cerrno>   // traitfix8c（4a）：wcstol 的 ERANGE（超范围不再被饱和成边界值）
#include <cstdint>   // traitfix8b（8）：uintptr_t（RCON 连接打标）
#include <cstdio>
#include <cstdlib>   // 第三轮（严格解析）：wcstod / wcstol
#include <cwchar>    // 第三轮（严格解析）：宽字符版 wcstod / wcstol
#include <fstream>
#include <functional>   // traitfix8b（4）：LoadUtf8Kv 回调改 std::function（点数表要捕获临时表）
#include <map>
#include <mutex>
#include <set>       // traitfix5（R-03 二轮）：无日志覆盖订单的内存标记
#include <string>
#include <utility>
#include <vector>
#include "QuoteUiProtocol.h"
#include "UiNetExecSnapshot.h"
#include "QuoteFairQueue.h"

namespace
{
    // ---------------------------------------------------------------- job queue
    struct Job
    {
        int kind = 0;              // 1=add 2=del 3=list
        std::wstring player;       // platform name or character name（by_id 时不用）
        bool by_id = false;        // true = 目标用 DinoID 指定（kind=21 复用：命令显式带了 id: ⇒ 执行体里不许退化到"最近的龙"）
        bool by_name = false;      // true = 目标用恐龙名字（子串）匹配
        std::wstring name_sub;     // by_name 时的匹配子串
        unsigned int id1 = 0;
        unsigned int id2 = 0;
        std::wstring trait;        // 已归一化为引擎内部名（英文）
        int tier = 0;
        std::wstring eos;          // 下单玩家的 EOS（发货失败要退费用）
        int cost = 0;              // 这单实际扣了多少点（>0 才需要退）
        std::wstring order;        // 订单号（v1.3：机器人下单专用通道）
        std::vector<std::pair<std::wstring, int>> bundle;   // v1.4：词条礼包（词条,层级）列表
        std::wstring text;         // v1.9.8：随任务带的自由文本（面板文本推送用；kind=20 提示/数据正文；kind=21 显式 id 原串）
        float radius = 0.f;        // v1.11.0：龙列表搜索半径（0 = 用配置默认 list_radius）
        bool need_charge = false;  // 线程修复：插件自扣的单 —— 回调线程只入队不扣钱，
                                   //   由 Tick（游戏线程）先扣点+写流水再发货（见 PluginChargeInTick）
        bool recover = false;      // traitfix4（R-03）：true = 来自启动时挂起订单扫描的补发/退费恢复单
                                   //   （走 kind=1 的既有发货/退款路径，但审计要标"补发"，订单结成 DELIVERED）
        //  traitfix8c（2）：这单的扣费占位（g_pending_charge）已在预检准入时【原子预占】到位 ⇒ true。
        //   扣费入口据此决定"只挡别人"（>1）还是"就地补占"（=0）；扣费失败立刻释放，
        //   发货/退款终态仍由 DecrementPendingCharge 递减。kind 1 专用，其余不用。
        bool pre_reserved = false;
        std::string targetGuardOwner, targetGuardKind;
        std::uint64_t buyerPlayerDataId=0; FWeakObjectPtr buyerController{};
        // 线程修复（第二/三轮，kind 15~21 专用；kind 1~14 不用这两个字段，行为一个不变）：
        int op = 0;                //   操作码 —— 区分同一 kind 下的具体意图：
                                   //     kind=18（改点数）：1=设点数 2=加点 3=删点数
                                   //     kind=17（查点数）：1=file 模式按角色名查（要 FindPlayer） 2=db 直查
                                   //     kind=20（提示/数据）：1=提示（原样发） 2=数据（加 #ZS| 前缀发）
        int points = 0;            //   点数数值 —— kind=18 设点数/加点 的目标值（其余不用）
        //  traitfix8b（8）：结果信箱的调用方标识 —— 发起这条任务的调用方（游戏内管理员的 EOS /
        //   RCON 连接标记）。执行体写回执时带上；`Trait 结果` 只取"无标识的旧行 + 自己的行"，
        //   两个并发 drain 不再互相取走对方的回执。kind 1~14 与恢复单不用（不走信箱），行为不变
        std::wstring caller;
    };

    TargetGuardJournal::Journal& UiTargetGuard();
    UiTargetAdmission::Table& UiTargetAdmissionTable();
    std::wstring NewOrderId();
    std::uint64_t UiCurrentPlayerDataId(AShooterPlayerController* pc);
    std::string UiNewOrderId();
    APrimalDinoCharacter* FindUniqueUiDino(unsigned int id1,unsigned int id2,bool& duplicate);
    bool UiOrdersWriteDurable(const Job& j,const std::wstring& state,const std::wstring& note);
    bool CloseJobTargetGuard(const Job& j,bool terminalEvidence);
    bool JobTargetGuardHeld(const Job& j);
    std::mutex g_mu;
    std::vector<Job> g_jobs;
    void PumpQuoteUi();
    // traitfix4（R-03）：订单号自增序号 —— 光用 tick 取模在极端情况会撞号，
    //   挂起记录按订单号结账，撞号=把别人的单结掉 ⇒ 加一个进程内单调递增后缀保证唯一
    // traitfix5（R-03 修复2）：光"进程内"递增还不够 —— 重启后归零仍可能与历史日志里的号相撞
    //   （扫描器以订单号为唯一 key，撞号=两单并成一单）⇒ 启动扫描时从日志取最大序号续用，
    //   见 RecoverPendingOrders / OrdersScanPending 的 maxSeq。
    std::atomic<unsigned long long> g_order_seq{ 0 };

    // =========================================================================================
    // v1.23.2（B/C）：下单预检用的小状态 + 小工具
    //   pending：同一玩家 + 同一只龙 + 同一条词条 的已扣费但还没发货任务数
    //            （面板「确认」连点两下只差 1 秒 ⇒ 两单都过引擎检查 ⇒ 第二单被拒再退费）
    //   errors ：最近一次下单被拒的原因（下次给该玩家推商店数据时搭 ||ERR| 段带出去；但资产扫描
    //            _modassets_dig_A/B 确认客户端 mod 当前**无消费者** ⇒ 玩家看到的拒单原因走聊天 Say/NotifyLater 那条路）
    //    占位/处理中状态由 g_push_mu 保护；需同时查看队列时统一按 g_push_mu → g_mu 加锁，反向禁止。
    static std::map<std::wstring, int> g_pending_charge;
    static std::map<std::wstring, std::wstring> g_pending_error;
    //  traitfix8e（P2-B）：占位键 → 关联订单号（扣费生成订单号时/启动恢复登记时写入）——
    //   只为 `Trait 占位` 列表能带出"这占位对应哪一单"；不参与任何放行/扣费判定
    static std::map<std::wstring, std::wstring> g_pending_charge_oid;
    static std::mutex g_push_mu;
    // 正在 Tick 中执行、已从队列取出但尚未进入搜索/终态的占位持有任务；由 g_push_mu 保护。
    static std::map<std::wstring, int> g_pending_charge_processing;

    // 下面这几个帮助函数定义在文件后半段 ⇒ 预检要在 EnqueueBuyReq 里调用它们，
    //   必须先在这里前置声明（否则 MSVC 会在调用点直接报"找不到标识符"）
    //    注意 DinoRef 本身也要前置声明（它定义在 1200 行附近，比这里晚）
    struct DinoRef;
    APrimalDinoCharacter* NearestDino(AShooterPlayerController* pc, float radius);
    bool GetSelection(const std::wstring& player, DinoRef& out);
    APrimalDinoCharacter* FindDinoById(unsigned int id1, unsigned int id2);
    void StartSearch(const Job& j);
    // 线程修复（第二轮）：RunPrecheckJob（kind=15）也要数词条总数 —— 它定义在 3400 行附近，
    //   比下面的执行体晚，必须先前置声明（MSVC 不允许先用后定义）
    int CountTraitsOnDino(APrimalDinoCharacter* dn);

    //   key = EOS + "|" + 词条内部英文名 + "|" + DinoID1 + "|" + DinoID2
    //      带 0（DinoID 没拿到）时退化成按玩家+词条一门 ⇒ 宁可严一点也不重复扣费
    std::wstring PendingKey(const std::wstring& eos, const std::wstring& trait,
                            unsigned int id1, unsigned int id2)
    {
        return eos + L"|" + trait + L"|" + std::to_wstring(id1) + L"|" + std::to_wstring(id2);
    }

    void DecrementPendingCharge(const Job& j)
    {
        if (j.eos.empty()) return;                       // 没扣过费的单不用算
        const std::wstring pk = PendingKey(j.eos, j.trait, j.id1, j.id2);
        std::lock_guard<std::mutex> lk(g_push_mu);
        std::map<std::wstring, int>::iterator it = g_pending_charge.find(pk);
        if (it == g_pending_charge.end()) return;
        if (--(it->second) <= 0)
        {
            g_pending_charge.erase(it);
            g_pending_charge_oid.erase(pk);   // traitfix8e（P2-B）：占位结清 ⇒ 关联订单号一并清掉
        }
    }

    //  traitfix8f（条二）：分片搜索【在途发货任务】的占位键快照 ——
    //   搜索中的任务已从 g_jobs 出队、还没到终态，但它的扣费占位还在表里（占位计数含它）。
    //   `Trait 占位 清` 判在途时若只扫队列就会漏掉它 ⇒ 清掉整 key 后同 key 新单照常预占，
    //   重演复验 8e §5 的双扣时序。StartSearch 写入、搜索终态清空；只给
    //   `Trait 占位` 的在途判定用，不参与任何扣费/放行判定。
    static std::wstring g_search_pk;
    static std::mutex g_search_pk_mu;
    bool IsPendingChargeJob(const Job& j)
    {
        return !j.eos.empty() && (j.pre_reserved || j.need_charge || j.recover);
    }
    void PendingChargeProcessingEraseLocked(const Job& j)
    {
        if (j.eos.empty()) return;
        const std::wstring pk = PendingKey(j.eos, j.trait, j.id1, j.id2);
        std::map<std::wstring, int>::iterator it = g_pending_charge_processing.find(pk);
        if (it == g_pending_charge_processing.end()) return;
        if (--(it->second) <= 0) g_pending_charge_processing.erase(it);
    }
    void PendingChargeProcessingClear(const Job& j)
    {
        if (j.eos.empty()) return;
        std::lock_guard<std::mutex> lk(g_push_mu);
        PendingChargeProcessingEraseLocked(j);
    }
    class PendingChargeProcessingGuard
    {
    public:
        explicit PendingChargeProcessingGuard(const Job& job)
            : job_(job), tracked_(IsPendingChargeJob(job)) {}
        ~PendingChargeProcessingGuard() { if (tracked_) PendingChargeProcessingClear(job_); }
    private:
        const Job& job_;
        bool tracked_;
    };
    void SearchPkSet(const Job& j)      // 写：StartSearch；与处理中标记在同一保护区内移交
    {
        std::lock_guard<std::mutex> lk(g_push_mu);
        {
            std::lock_guard<std::mutex> lk2(g_search_pk_mu);
            //  没有占位键域的任务（如管理员手动加词条，eos 为空）不可能是占位持有者 ⇒ 存空串
            g_search_pk = j.eos.empty() ? std::wstring() : PendingKey(j.eos, j.trait, j.id1, j.id2);
        }
        if (IsPendingChargeJob(j)) PendingChargeProcessingEraseLocked(j);
    }
    void SearchPkClear(void)            // 清：搜索终态后（命中/未命中/兜底命中，均在游戏线程）
    {
        std::lock_guard<std::mutex> lk(g_search_pk_mu);
        g_search_pk.clear();
    }
    bool SearchPkIs(const std::wstring& pk)   // 读：`Trait 占位`（命令回调线程）
    {
        std::lock_guard<std::mutex> lk(g_search_pk_mu);
        return !g_search_pk.empty() && g_search_pk == pk;
    }

    void SetPendingError(const std::wstring& eos, const std::wstring& why)
    {
        if (eos.empty()) return;
        std::lock_guard<std::mutex> lk(g_push_mu);
        g_pending_error[eos] = why;
    }
    // =========================================================================================

    // =========================================================================================
    // 线程修复（第二轮，第三轮扩到 kind 15~21）：结果信箱 —— kind 15~21 执行体（Tick/游戏线程）与管理员（命令回调线程）
    //   之间的回执通道。Tick 线程写（MailboxAdd），回调线程读（`Trait 结果` → MailboxDrain）
    //   ⇒ 必须加锁。锁的用法照上面的 g_push_mu：专用锁 + std::lock_guard，
    //   只在这一段里用，不与 g_mu / g_push_mu 嵌套 ⇒ 无锁顺序问题。
    //   最多保存最近 20 行，每行前面加本地时间 HH:MM:SS。
    static std::mutex g_result_mu;
    //  traitfix8b（8）：每行带调用方标识 —— (tag, line)，tag 空 = 老路径/无标识 ⇒ 任何 drain 都能取
    //   （老行为不变）；tag 非空 ⇒ 只归"发起的那个调用方"取，别的 drain 拿不走
    static std::vector<std::pair<std::wstring, std::wstring>> g_result_box;
    //  traitfix8b（8）：当前执行体的调用方标识 —— Tick 派发任务时从 j.caller 装入，
    //   执行体里的 MailboxAdd（不带 tag）按它打标；只在执行体里读，出执行体即被下一条覆盖
    static std::wstring g_result_caller_now;

    // 执行体收尾专用：追加恰好一行到信箱，并把同一句话写进插件日志（warn=true 用 warn 级别）
    //  tag 非空时按显式 tag 打标（保留扩展口）；执行体里的调用一律不带 tag ⇒ 用 g_result_caller_now
    void MailboxAdd(const std::wstring& line, bool warn, const std::wstring& tag = L"")
    {
        SYSTEMTIME st;
        GetLocalTime(&st);
        wchar_t hhmmss[16];
        swprintf_s(hhmmss, L"%02d:%02d:%02d ", st.wHour, st.wMinute, st.wSecond);
        const std::wstring full = std::wstring(hhmmss) + line;
        {
            std::lock_guard<std::mutex> lk(g_result_mu);
            g_result_box.push_back(std::make_pair(tag.empty() ? g_result_caller_now : tag, full));
            if (g_result_box.size() > 20) g_result_box.erase(g_result_box.begin(), g_result_box.end() - 20);
        }
        if (warn) Log::GetLog()->warn("[ZeroARKTrait] result: {}", AsaApi::Tools::Utf8Encode(line));
        else      Log::GetLog()->info("[ZeroARKTrait] result: {}", AsaApi::Tools::Utf8Encode(line));
    }

    // `Trait 结果`：把信箱里现有的行全部回执出去并清空（纯内存读取；不碰引擎、不碰数据库）
    //  traitfix8b（8）：caller 非空 ⇒ 只取"无标识行 + 自己的行"，别人的行留在信箱里；
    //   caller 为空（老路径：服务端控制台等拿不到发起人的场景）⇒ 取走全部，行为与旧版一致
    std::wstring MailboxDrain(const std::wstring& caller = L"")
    {
        std::vector<std::pair<std::wstring, std::wstring>> keep;
        std::vector<std::wstring> take;
        {
            std::lock_guard<std::mutex> lk(g_result_mu);
            for (size_t i = 0; i < g_result_box.size(); ++i)
            {
                if (caller.empty() || g_result_box[i].first.empty() || g_result_box[i].first == caller)
                    take.push_back(g_result_box[i].second);
                else
                    keep.push_back(g_result_box[i]);
            }
            g_result_box.swap(keep);
        }
        if (take.empty()) return L"OK: no results";
        std::wstring out;
        for (size_t i = 0; i < take.size(); ++i)
        {
            if (i) out += L"\n";
            out += take[i];
        }
        return out;
    }
    // =========================================================================================


    // 命令名：英文 + 中文别名，两套都注册（中英文都认）
    const std::wstring CMD_ADD  = L"TraitAdd";
    const std::wstring CMD_DEL  = L"TraitDel";
    const std::wstring CMD_LIST = L"TraitList";
    const std::wstring CMD_HELP = L"TraitHelp";

    const std::wstring CMD_ADD_CN  = L"词条加";
    const std::wstring CMD_DEL_CN  = L"词条删";
    const std::wstring CMD_LIST_CN = L"词条列表";
    const std::wstring CMD_HELP_CN = L"词条帮助";

    // ------------------------------------------------------------------ helpers
    std::wstring Trim(const std::wstring& s)
    {
        const size_t b = s.find_first_not_of(L" \t\r\n");
        if (b == std::wstring::npos) return L"";
        const size_t e = s.find_last_not_of(L" \t\r\n");
        return s.substr(b, e - b + 1);
    }

    std::wstring ToLowerAscii(const std::wstring& s)
    {
        std::wstring r = s;
        for (size_t i = 0; i < r.size(); ++i)
            if (r[i] >= L'A' && r[i] <= L'Z') r[i] = (wchar_t)(r[i] - L'A' + L'a');
        return r;
    }

    //  第三轮（严格解析）：_wtof / _wtoi 接受"数字前缀 + 垃圾"（"1abc" 会被当 1、
    //   "0.1125xxx" 会被当 0.1125）⇒ 配置里的手误可能被静默收下。
    //   下面两个小函数要求【整串】能被完全解析（允许首尾空白），其它一律失败。
    //   只用于配置数值（物种系数 / 价格表 / species_coef_min/max / use_species_default），
    //   解析失败由调用方按各自现有的失败路径处理（记 error / 按 0 / 按未启用）。
    bool StrictFloat(const std::wstring& s, double& out)
    {
        const std::wstring t = Trim(s);
        if (t.empty()) return false;
        wchar_t* end = nullptr;
        const double v = wcstod(t.c_str(), &end);
        if (end != t.c_str() + t.size()) return false;   // 没吃满整串（或一个字符都没吃）⇒ 失败
        out = v;
        return true;
    }

    bool StrictInt(const std::wstring& s, int& out)
    {
        const std::wstring t = Trim(s);
        if (t.empty()) return false;
        wchar_t* end = nullptr;
        errno = 0;
        const long v = wcstol(t.c_str(), &end, 10);
        if (end != t.c_str() + t.size()) return false;   // 没吃满整串（或一个字符都没吃）⇒ 失败
        //  traitfix8c（4a）：整串吃满但超出 long 可表示范围 ⇒ wcstol 饱和成 LONG_MAX/MIN 并置 ERANGE
        //   —— 原来看不出，"5000000000" 会被当成 2147483647 收下。现在拒绝（绝不回绕/饱和）。
        if (errno == ERANGE) return false;
        out = (int)v;
        return true;
    }

    //  traitfix8b（2）：整串十进制数字（不允许负号/空白 —— 层级、条数这类输入没有负数）
    bool AllDigits(const std::wstring& s)
    {
        if (s.empty()) return false;
        for (size_t i = 0; i < s.size(); ++i)
            if (s[i] < L'0' || s[i] > L'9') return false;
        return true;
    }

    //  traitfix8c（3）：id: 段的十进制 → unsigned int —— 逐位累加、乘 10 前判溢出，
    //   超出 0..4294967295 返回 false（绝不回绕：原来 _wtoi64 截成低 32 位再 cast，
    //   "4294967297" 会变成 1，可能指到另一只龙）。正常面板发出的 32 位数值行为不变。
    bool ParseDinoIdU32(const std::wstring& s, unsigned int& out)
    {
        if (!AllDigits(s)) return false;
        unsigned long long acc = 0;
        for (size_t i = 0; i < s.size(); ++i)
        {
            const unsigned long long d = (unsigned long long)(s[i] - L'0');
            if (acc > 429496729ULL || (acc == 429496729ULL && d > 5ULL)) return false;   // acc*10+d 会超 UINT_MAX
            acc = acc * 10ULL + d;
        }
        out = (unsigned int)acc;
        return true;
    }

    //  traitfix8b（3）：EOS ID 必须是 32 位十六进制（与 :3074 推送路径同口径；拼 SQL 前的硬校验）
    bool IsEosId(const std::wstring& s)
    {
        return s.size() == 32 &&
               s.find_first_not_of(L"0123456789abcdefABCDEF") == std::wstring::npos;
    }

    //  traitfix8b（1）：布尔配置严格解析 —— 1/true/yes/on ⇒ true，0/false/no/off ⇒ false；
    //   其它值返回 false（= 解析失败），调用方保持该键的默认值并记一条 warn（既不 fail-open 也不误伤）
    bool ParseBoolStrict(const std::wstring& s, bool& out)
    {
        const std::wstring t = Trim(s);
        if (_wcsicmp(t.c_str(), L"1") == 0 || _wcsicmp(t.c_str(), L"true") == 0 ||
            _wcsicmp(t.c_str(), L"yes") == 0 || _wcsicmp(t.c_str(), L"on") == 0)
        { out = true; return true; }
        if (_wcsicmp(t.c_str(), L"0") == 0 || _wcsicmp(t.c_str(), L"false") == 0 ||
            _wcsicmp(t.c_str(), L"no") == 0 || _wcsicmp(t.c_str(), L"off") == 0)
        { out = false; return true; }
        return false;
    }

    //  traitfix8b（1）：剥掉配置值里的行内注释（` ;` / ` #` 起）——
    //   旧代码拿整串比较，`buy_request=0 ; 关` 的值永远不等于 "0" ⇒ 被当成 true（fail-open）
    std::wstring StripInlineComment(const std::wstring& v)
    {
        size_t cut = v.find(L" ;");
        const size_t cut2 = v.find(L" #");
        if (cut2 != std::wstring::npos && (cut == std::wstring::npos || cut2 < cut)) cut = cut2;
        if (cut == std::wstring::npos && !v.empty() && (v[0] == L';' || v[0] == L'#')) cut = 0;
        if (cut == std::wstring::npos) return v;
        return Trim(v.substr(0, cut));
    }

    void Split(const std::wstring& s, std::vector<std::wstring>& out)
    {
        out.clear();
        size_t i = 0;
        while (i < s.size())
        {
            while (i < s.size() && (s[i] == L' ' || s[i] == L'\t')) ++i;
            const size_t start = i;
            while (i < s.size() && s[i] != L' ' && s[i] != L'\t') ++i;
            if (i > start) out.push_back(s.substr(start, i - start));
        }
    }

    // drop the leading command word
    std::wstring StripCmd(const std::wstring& line, const std::wstring& cmd)
    {
        const std::wstring t = Trim(line);
        if (t.size() > cmd.size() && _wcsnicmp(t.c_str(), cmd.c_str(), cmd.size()) == 0)
            return t.substr(cmd.size());
        return t;
    }

    // 所有命令名（中英文），用于"剥壳"：行首若是命令名就丢掉它
    const std::wstring* AllCmds(size_t& n)
    {
        static const std::wstring kAll[] = {
            L"Trait", L"trait",
            L"TraitAdd", L"TraitDel", L"TraitList", L"TraitHelp"
        };
        n = sizeof(kAll) / sizeof(kAll[0]);
        return kAll;
    }

    std::wstring StripAnyCmd(const std::wstring& line)
    {
        const std::wstring t = Trim(line);
        const size_t sp = t.find_first_of(L" \t");
        const std::wstring first = (sp == std::wstring::npos) ? t : t.substr(0, sp);

        size_t n = 0;
        const std::wstring* all = AllCmds(n);
        for (size_t i = 0; i < n; ++i)
        {
            if (_wcsicmp(first.c_str(), all[i].c_str()) == 0)
                return (sp == std::wstring::npos) ? L"" : t.substr(sp + 1);
        }
        return t;
    }

    // 还原"UTF-8 字节被按单字节码页解码"造成的乱码：
    //   例：'加'(E5 8A A0) 到达时变成 U+FFE5 U+FF8A U+FFA0（byte -> 0xFF00+byte）
    // 规则：把 0xFF00..0xFFFF 的字符按低 8 位还原成字节，再整体按 UTF-8 解码。
    std::wstring TryFixUtf8Mojibake(const std::wstring& s)
    {
        std::string bytes;
        bytes.reserve(s.size());
        bool any_high = false;
        for (size_t i = 0; i < s.size(); ++i)
        {
            const wchar_t c = s[i];
            if (c < 0x80)
            {
                bytes.push_back(static_cast<char>(c));
            }
            else if (c >= 0xFF00 && c <= 0xFFFF)
            {
                bytes.push_back(static_cast<char>(c & 0xFF));
                any_high = true;
            }
            else
            {
                return s;   // 不是这种乱码，原样返回
            }
        }
        if (!any_high) return s;

        const std::wstring out = AsaApi::Tools::Utf8Decode(bytes);
        return out.empty() ? s : out;
    }

    // fmt::format treats { } specially
    std::wstring Esc(const std::wstring& s)
    {
        std::wstring o;
        o.reserve(s.size() + 8);
        for (size_t i = 0; i < s.size(); ++i)
        {
            const wchar_t c = s[i];
            if (c == L'{') o += L"{{";
            else if (c == L'}') o += L"}}";
            else o += c;
        }
        return o;
    }

    // `SendServerMessage` 这条通道不解析富文本 ⇒ 消息里的 `<RichColor …></>`
    //   会原样显示出来
    //   ⇒ 这里把标记剥掉，并把标签里的颜色抠出来交给 SendServerMessage 的 FLinearColor
    std::wstring StripRichColorTag(const std::wstring& in, FLinearColor& col)
    {
        std::wstring out;
        const std::wstring open = L"<RichColor";
        for (size_t i = 0; i < in.size(); )
        {
            if (in.compare(i, open.size(), open) == 0)
            {
                const size_t gt = in.find(L'>', i);
                if (gt == std::wstring::npos) break;
                const std::wstring tag = in.substr(i, gt - i + 1);
                const size_t q1 = tag.find(L'"');
                const size_t q2 = (q1 == std::wstring::npos) ? std::wstring::npos : tag.find(L'"', q1 + 1);
                if (q1 != std::wstring::npos && q2 != std::wstring::npos)
                {
                    const std::wstring cvals = tag.substr(q1 + 1, q2 - q1 - 1);
                    float rgba[4] = { 0.25f, 0.9f, 1.f, 1.f };
                    int n = 0;
                    size_t p = 0;
                    while (n < 4)
                    {
                        const size_t c = cvals.find(L',', p);
                        const std::wstring one = (c == std::wstring::npos) ? cvals.substr(p) : cvals.substr(p, c - p);
                        if (!one.empty()) rgba[n++] = (float)_wtof(one.c_str());
                        if (c == std::wstring::npos) break;
                        p = c + 1;
                    }
                    if (n >= 3) col = FLinearColor(rgba[0], rgba[1], rgba[2], (n >= 4) ? rgba[3] : 1.f);
                }
                i = gt + 1;
                continue;
            }
            if (in.compare(i, 3, L"</>") == 0) { i += 3; continue; }
            if (in.compare(i, 12, L"</RichColor>") == 0) { i += 12; continue; }
            out += in[i++];
        }
        return out;
    }

    // Explicit player text only. Legacy Say remains unchanged for machine payloads.
    std::wstring MsgRaw(const std::wstring& key);
    std::wstring OptionalMsgRaw(const std::wstring& key);
    std::wstring ChatSafeValue(std::wstring value)
    {
        for (auto& c : value) {
            if (c == L'<') c = L'＜';
            else if (c == L'>') c = L'＞';
        }
        return value;
    }
    void SayRich(AShooterPlayerController* pc, const std::wstring& text, const std::wstring* logText = nullptr, bool writeLog = true)
    {
        if (writeLog) Log::GetLog()->info("[ZeroARKTrait] {}", AsaApi::Tools::Utf8Encode(logText ? *logText : text));
        if (!pc) return;
        const std::wstring configured = OptionalMsgRaw(L"ChatSender");
        const std::wstring sender = configured == L"[msg:ChatSender]" || configured.empty()
            ? L"ZeroARKTrait" : configured;
        const std::wstring body = text.find(L"<RichColor") != std::wstring::npos ? text :
            L"<RichColor Color=\"0.25,0.9,1,1\">" + text + L"</>";
        AsaApi::GetApiUtils().SendChatMessage(pc, FString(sender.c_str()), L"{}", body.c_str());
    }
    void Say(AShooterPlayerController* pc, const std::wstring& text)
    {
        Log::GetLog()->info("[ZeroARKTrait] {}", AsaApi::Tools::Utf8Encode(text));
        if (pc != nullptr)
        {
            FLinearColor col(0.25f, 0.9f, 1.f, 1.f);
            const std::wstring plain = StripRichColorTag(text, col);   // 剥标记 + 取色
            const std::wstring e = Esc(plain);
            AsaApi::GetApiUtils().SendServerMessage(pc, col, e.c_str());
        }
    }

    // ------------------------------------------------------------------ lookups
    AShooterPlayerController* FindPlayer(const std::wstring& name)
    {
        if (name.empty()) return nullptr;
        FString f(name.c_str());
        AShooterPlayerController* pc = AsaApi::GetApiUtils().FindPlayerFromPlatformName(f);
        if (pc != nullptr) return pc;
        TArray<AShooterPlayerController*> arr =
            AsaApi::GetApiUtils().FindPlayerFromCharacterName(f, ESearchCase::Type::IgnoreCase, false);
        if (arr.Num() > 0) return arr[0];
        return nullptr;
    }

    // Purchase-only exact-name resolution: no first match on ambiguous names.
    AShooterPlayerController* FindUniquePurchasePlayer(const std::wstring& name)
    {
        if(name.empty()||!Globals::IsInGameThread())return nullptr;
        UWorld* world=AsaApi::GetApiUtils().GetWorld();if(!world)return nullptr;
        TArray<AActor*> actors;UGameplayStatics::GetAllActorsOfClass(world,AShooterPlayerController::StaticClass(),&actors);
        AShooterPlayerController* result=nullptr;
        for(int i=0;i<actors.Num();++i){auto* pc=static_cast<AShooterPlayerController*>(actors[i]);
            if(!pc||!pc->NetConnectionField().Get())continue;
            const FString platform=AsaApi::GetApiUtils().GetSteamName(pc);
            const FString character=AsaApi::GetApiUtils().GetCharacterName(pc);
            if(_wcsicmp(*platform,name.c_str())!=0 && _wcsicmp(*character,name.c_str())!=0)continue;
            if(result && result!=pc)return nullptr;result=pc;
        }
        return result;
    }

    // 待发通知 —— 玩家不在线时先把"结果+原因"存着，等他上线立刻推给他。
    //   用户要求：加词条的成功/失败 + 失败原因必须让玩家收到 （在线直接推、离线排队）
    struct NotifyItem { std::wstring player; std::wstring text; std::wstring chatText; unsigned long long ts; };
    static std::vector<NotifyItem> g_notify;
    static unsigned long long g_notify_check = 0;

    void NotifyLater(const std::wstring& player, const std::wstring& text, const std::wstring* chatText = nullptr)
    {
        if (player.empty() || text.empty()) return;
        if (g_notify.size() >= 200) g_notify.erase(g_notify.begin());   // 上限 200 条，防爆
        NotifyItem it; it.player = player; it.text = text; it.chatText = chatText ? *chatText : text; it.ts = GetTickCount64();
        g_notify.push_back(it);
        Log::GetLog()->info("[ZeroARKTrait] notify queued for {}: {}",
                            AsaApi::Tools::Utf8Encode(player), AsaApi::Tools::Utf8Encode(text));
    }

    void NotifyJobBuyer(const Job& j,const std::wstring& text,const std::wstring* chatText=nullptr)
    {
        if(j.targetGuardKind!="LEGACY") {NotifyLater(j.player,text,chatText);return;}
        auto weakBuyer=j.buyerController;auto* obj=weakBuyer.Get();
        if(!obj||!static_cast<AShooterPlayerController*>(obj)->IsA(AShooterPlayerController::StaticClass()))return;
        auto* pc=static_cast<AShooterPlayerController*>(obj);
        if(!pc->NetConnectionField().Get()||std::wstring(*pc->GetEOSId())!=j.eos||!UiPlayerIdentity::Matches(j.buyerPlayerDataId,UiCurrentPlayerDataId(pc)))return;
        SayRich(pc,chatText?*chatText:text,&text);
    }
    // 每 2 秒扫一次：人上线了就推；超过 24 小时还没送到就丢
    void PumpNotifications()
    {
        const unsigned long long now = GetTickCount64();
        if (g_notify_check != 0 && now - g_notify_check < 2000ULL) return;
        g_notify_check = now;
        for (size_t i = 0; i < g_notify.size(); )
        {
            if (now - g_notify[i].ts > 24ULL * 3600ULL * 1000ULL)
            {
                g_notify.erase(g_notify.begin() + i);
                continue;
            }
            AShooterPlayerController* pc = FindPlayer(g_notify[i].player);
            if (pc == nullptr) { ++i; continue; }
            SayRich(pc, g_notify[i].chatText, &g_notify[i].text);
            g_notify.erase(g_notify.begin() + i);
        }
    }

    APrimalDinoCharacter* NearestDino(AShooterPlayerController* pc, float radius)
    {
        const auto owner = TraitWorld::Resolve(pc);
        FVector loc{};
        if (!owner.id || !TraitWorld::Location(owner.origin,loc) || !std::isfinite(radius) || radius<=0) return nullptr;
        TArray<AActor*> actors = AsaApi::GetApiUtils().GetAllActorsInRange(
            loc, radius, EServerOctreeGroup::Type::DINOPAWNS);

        APrimalDinoCharacter* best = nullptr;
        double best_d2 = 1e30;
        const int myTeam=pc->TargetingTeamField();
        if (!myTeam) return nullptr;
        for (int i = 0; i < actors.Num(); ++i)
        {
            AActor* a = actors[i];
            if (!a || !a->IsA(APrimalDinoCharacter::StaticClass())) continue;
            auto* d = static_cast<APrimalDinoCharacter*>(a);
            double d2 = 0;
            if (!TraitWorld::Measured(loc,d,radius,d2) || !TraitWorld::Candidate(myTeam,d)) continue;
            if (d2 < best_d2)
            {
                best_d2 = d2;
                best = static_cast<APrimalDinoCharacter*>(a);
            }
        }
        return best;
    }

    UGeneTraitDefinitions* TraitDefs()
    {
        UPrimalGameData* gd = AsaApi::GetApiUtils().GetGameData();
        if (gd == nullptr) return nullptr;
        UClass* cls = gd->GeneTraits_DefinitionsField().uClass;
        if (cls == nullptr) return nullptr;
        return static_cast<UGeneTraitDefinitions*>(cls->GetDefaultObject(true));
    }

    std::wstring TraitNameOf(FName& n)
    {
        FString s = n.ToString();
        return std::wstring(*s);
    }

    //  traitfix8b（2）：方括号层级整串校验 —— 原来 _wtoi 前缀解析把 Numb[2oops] 静默当 2 级；
    //   现在 [] 里必须【整串】是数字才算给了层级，否则返回 false（tier 保持 0）：
    //   调用方按既有文案拒绝；未检查返回值的调用方行为与"没给层级"一致，只会更保守不会更松
    bool ParseTraitToken(const std::wstring& tok, std::wstring& name, int& tier)
    {
        name = tok;
        tier = 0;
        const size_t lb = tok.find(L'[');
        const size_t rb = tok.find(L']');
        if (lb != std::wstring::npos && rb != std::wstring::npos && rb > lb + 1)
        {
            name = tok.substr(0, lb);
            const std::wstring inner = tok.substr(lb + 1, rb - lb - 1);
            if (!AllDigits(inner)) return false;
            tier = _wtoi(inner.c_str());
        }
        return true;
    }

    // ---------------------------------------------------- 配置（zerotrait.ini）
    // 性能纪律：搜索半径越大、龙越多，越不能"一个 Tick 扫完"。
    //   所以按 DinoID / 名字搜索走 scan_budget_per_tick 的**分片推进**，每 Tick 有硬上限。
    struct Config
    {
        float near_radius = 5000.f;        // 按玩家找"最近的龙"的半径
        float id_search_radius = 15000.f;  // 按 DinoID / 名字搜索的半径（每名在线玩家周围）
        int   scan_budget = 2000;          // 每个 Tick 最多检查多少个 actor
        //  第三轮（R-05 残余）：搜索的硬终局 —— 上面那个"每 Tick 预算"只能保证单 Tick 不卡，
        //   但只要某个玩家半径内 actor 数 > 预算，游标每 Tick 归零就会永远重扫前缀、到不了后段。
        //   这两项给一次搜索整体加上限，超了就走"搜索未命中"路径收尾（0 = 不限）：
        int   search_max_actors = 200000;  // 一次搜索累计最多扫多少个 actor
        int   search_timeout_sec = 120;    // 一次搜索最长多少秒
        bool  chat_query = true;           // 是否开放玩家只读查询
        int   chat_cooldown_ms = 5000;     // 玩家查询冷却
        bool  buy_request = false;         // v1.10.0 是否允许玩家在游戏里"下单"（入队等机器人拉取）
        float list_radius = 8000.f;        // v1.11.0 `trait 龙` 的搜索半径（cm ⇒ 80 米）
        int   list_max = 15;               // v1.11.0 `trait 龙` 最多列出几只
        //  traitfix4（R-14）：g_jobs 长度上限 —— 原来 12 处 push_back 只加锁不判长度，
        //    队列无界增长（每 Tick 只消化 1 条、搜索进行中整 Tick 不出队）。
        //    默认 64 的理由：满负荷消化速度 ≈1 条/秒 ⇒ 64 ≈ 1 分钟的突发容量，
        //    按购买队列限制；超出即拒（回执写"排太多、稍后再试"）。
        int   queue_max = 64;
        //  traitfix5（R-03 修复4）：订单日志 ZeroARKTrait-orders.log 的留存控制 ——
        //    orders_compact = true：启动扫描完成后，把"已结单"（最后一行状态为 DELIVERED/REFUNDED
        //      的订单）的全部历史行从日志里压实掉并重写文件；未结单（PENDING/DELIVERING/REFUNDING/CHARGE_UNCLEAR）
        //      与未知状态行的历史一条不丢，另保序号最大的那条订单（跨重启续号要靠它，见修复2）。
        //    orders_journal_max_mb：启动时日志超过该大小（MB）才动手压实；0 = 永不压实（旧行为，
        //      日志无限增长）。压实后仍超限 = 未结单堆得太多，只会 warn+审计喊人，绝不会丢未结单。
        bool  orders_compact = true;
        int   orders_journal_max_mb = 16;
    };
    Config g_cfg;

    // 搜索状态（跨 Tick 推进；避免一次性枚举几千只龙卡住主线程）
    struct SearchState
    {
        bool active = false;
        Job  job;
        bool by_name = false;
        std::wstring name;
        std::vector<FVector> locs;
        int player_idx = 0;
        TArray<AActor*> actors;
        int actor_cursor = 0;
        int scanned = 0;
        unsigned long long started = 0;      // v1.3：用于进度回执与耗时统计
        unsigned long long last_report = 0;
        //  第三轮（R-05 残余）：硬终局状态（见 AdvanceSearch 顶部的说明）
        bool over_limit = false;             // true = 已触发"扫描数/耗时超限"，收尾时要与"扫完没找到"区分
        bool budget_warned = false;          // "快照比单 Tick 预算大"的 warn 一次搜索只打一条，防刷屏
    };
    SearchState g_search;

    // ---------------------------------------------------- 审计日志（v1.3）
    // traitfix4（R-16）：审计文件被【游戏线程 Tick/执行体】与【命令回调线程（RCON/控制台/聊天）】
    //   两侧并发追加，原来函数内无锁 —— 并发 append 同一文件可能交错出烂行。
    //   加一把专用互斥锁：追加（AuditLog）与整文件回查（QueryAuditByOrder）都拿同一把。
    //   死锁自查：AuditLog / QueryAuditByOrder 函数体内不再调任何其它加锁函数
    //     （NowStamp / Utf8Encode 均无锁）；外部调用点即便已持 g_push_mu / g_mu，
    //     也只是"外锁 → g_audit_mu"单向嵌套，全文没有"持 g_audit_mu 再拿外锁"的路径 ⇒ 无死锁。
    static std::mutex g_audit_mu;
    // 按订单号在审计文件里回查（v1.4：机器人不用去读文件，直接问服务器）
    std::wstring QueryAuditByOrder(const std::wstring& order)
    {
        if (order.empty()) return L"订单号为空";
        const std::wstring path = AsaApi::Tools::Utf8Decode(
            AsaApi::Tools::GetCurrentDir() + "/ArkApi/Plugins/ZeroARKTrait/trait_audit.log");
        std::ifstream f(AsaApi::Tools::Utf8Encode(path).c_str(), std::ios::binary);
        if (!f.is_open()) return L"审计文件还不存在";

        std::vector<std::wstring> hits;
        std::string line;
        {   // traitfix4（R-16）：读审计也要拿同一把锁 —— 防止读到并发追加写了一半的行
            std::lock_guard<std::mutex> lk(g_audit_mu);
            while (std::getline(f, line))
            {
                const std::wstring w = AsaApi::Tools::Utf8Decode(line);
                if (w.find(order) != std::wstring::npos)
                {
                    hits.push_back(w);
                    if (hits.size() > 5) hits.erase(hits.begin());   // 只保留最近 5 条
                }
            }
        }
        if (hits.empty()) return std::wstring(L"订单 ") + order + L" 没有任何审计记录";
        std::wstring out = std::wstring(L"订单 ") + order + L" 共 " + std::to_wstring(hits.size()) + L" 条：";
        for (size_t i = 0; i < hits.size(); ++i) out += L"\n" + hits[i];
        return out;
    }

    std::wstring NowStamp()
    {
        SYSTEMTIME st;
        GetLocalTime(&st);
        wchar_t buf[64];
        swprintf_s(buf, L"%04d-%02d-%02d %02d:%02d:%02d",
                   st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        return std::wstring(buf);
    }

    // 追加一行到 ArkApi/Plugins/ZeroARKTrait/trait_audit.log（UTF-8，便于机器人对账）
    void AuditLog(const std::wstring& line)
    {
        const std::wstring path = AsaApi::Tools::Utf8Decode(
            AsaApi::Tools::GetCurrentDir() + "/ArkApi/Plugins/ZeroARKTrait/trait_audit.log");
        // traitfix4（R-16）：两侧线程并发追加同一文件 ⇒ 必须持锁（锁说明见上方 g_audit_mu 处）
        std::lock_guard<std::mutex> lk(g_audit_mu);
        std::ofstream f(AsaApi::Tools::Utf8Encode(path).c_str(), std::ios::app | std::ios::binary);
        if (!f.is_open()) return;
        f << AsaApi::Tools::Utf8Encode(NowStamp() + L" | " + line) << "\n";
        f.flush();
    }

    // ================= traitfix4（R-03）：挂起订单日志（扣点 ⇄ 发货 的可恢复记录）=================
    //   为什么不落 arkshoplogtransactions：那张表是【只追加的流水语义】（负数=扣点/正数=退点，
    //     事后靠 SUM(TotalPrice) 对账，还与 ArkShop 赞助共用）—— 往里 UPDATE 状态会毁掉流水口径；
    //   为什么不新落数据库表：R-03 要防的恰恰是"崩溃/停服/数据库不通"这类半路死掉的场景，
    //     把恢复记录放进点数库里，库一挂记录也跟着没了 ⇒ 恢复通道与故障源同生共死 ✗
    //   ⇒ 选择：插件目录本地追加式日志 ZeroARKTrait-orders.log（与 trait_audit.log 同目录同风格）：
    //     每行 `ORDER|<状态>|<订单号>|<EOS>|<玩家>|<词条>|<tier>|<实付>|<id1>|<id2>|<说明>|<时间>`
    //     同一订单号以最后一行为准（追加式，不改历史行）。
    //     状态（traitfix5 扩为五态，经典 WAL："写意图 → 做副作用 → 写结果"）：
    //       PENDING     扣点成功、尚未开始发货（可自动恢复：能补发就补发，否则退费）
    //       DELIVERING  引擎加词条【前】写的意图行 —— 重启看到它 ⇒ 副作用做没做不可知，
    //                   绝不盲目重做（防重复加词条），只审计喊人核对
    //       DELIVERED   发货成功（终态）
    //       REFUNDING   退款加点【前】写的意图行 —— 重启看到它 ⇒ 点加没加不可知，
    //                   绝不盲目重退（防重复加点），只审计喊人核对
    //       REFUNDED    退款成功（终态）
    //       CHARGE_UNCLEAR traitfix-chargesym（P0-1）新增：扣点 SQL【已发出但没拿到应答】⇒
    //                   扣没扣不可知、且【确定没发货】。与 DELIVERING/REFUNDING 同属"意图行未终态"
    //                   ⇒ 恢复扫描把它归 uncertain 桶（能找到、喊人工），绝不自动重做
    //                   （自动补发=可能白发货；自动退费=可能白加点）。
    //     为什么恢复时对 DELIVERING/REFUNDING 选"审计+保持挂起"而不是"查证后重做"：
    //       · 查词条是否已加到龙身上需要引擎调用，而启动扫描跑在 Plugin_Init（服务器还没 Ready），
    //         此时不能碰引擎；挪到 Tick 里查证又要新增一类恢复任务（把"查证-再决定"做成异步状态机），
    //         复杂度与出错面都大于收益；
    //       · 查流水表 arkshoplogtransactions 里该订单号有没有退款记录也不可靠：流水是 DB 表，
    //         恰恰在"数据库不通"的故障场景下查不到（而那正是最需要恢复的场景），且流水写入
    //         在加点成功之后，"流水里没有"不等于"点没加"；
    //       ⇒ 宁可不做（保持挂起+审计交人工），也不许重复扣/重复退/重复加 —— 与任务书口径一致。
    //     写失败会打 warn 并由调用方写审计"仍在挂起"——宁可喊出来，不许静默。
    static std::mutex g_orders_mu;
    // traitfix5（修复5）：PENDING/意图行落盘失败的订单号集合（受 g_orders_mu 保护）——
    //   "无日志覆盖"的订单仍照常发货（不阻断），但终态写成时补一条"此前无挂起记录"审计，
    //   让人工对账能一眼看全哪些订单没被恢复机制覆盖。审计文件本身是持久痕迹（可 grep）。
    static std::set<std::wstring> g_orders_nojournal;

    std::wstring OrdersFilePath()
    {
        return AsaApi::Tools::Utf8Decode(
            AsaApi::Tools::GetCurrentDir() + "/ArkApi/Plugins/ZeroARKTrait/ZeroARKTrait-orders.log");
    }

    void OrdersNoteNoJournal(const std::wstring& oid)
    {
        if (oid.empty()) return;
        std::lock_guard<std::mutex> lk(g_orders_mu);
        g_orders_nojournal.insert(oid);
    }
    // 有则摘除并返回 true（终态成功落盘时调用 ⇒ "无日志覆盖"状态解除）
    bool OrdersTakeNoJournal(const std::wstring& oid)
    {
        if (oid.empty()) return false;
        std::lock_guard<std::mutex> lk(g_orders_mu);
        return g_orders_nojournal.erase(oid) != 0;
    }

    // traitfix5（修复6）：写入与 flush 之后必须查流状态 —— 原来只在"打不开"时报失败，
    //   磁盘满/写失败会被当成成功（okOut 无条件 true）。现在：打不开、写坏、flush 后流不 good
    //   都算失败 ⇒ okOut=false，调用方据此写审计"终态未落盘/意图行落盘失败"。
    bool OrdersAppendLine(const std::wstring& line, bool* okOut = nullptr)
    {
        std::lock_guard<std::mutex> lk(g_orders_mu);
        std::ofstream f(AsaApi::Tools::Utf8Encode(OrdersFilePath()).c_str(), std::ios::app | std::ios::binary);
        if (!f.is_open())
        {
            Log::GetLog()->warn("[ZeroARKTrait] orders journal WRITE FAILED (open): {}",
                                AsaApi::Tools::Utf8Encode(OrdersFilePath()));
            if (okOut != nullptr) *okOut = false;
            return false;
        }
        f << AsaApi::Tools::Utf8Encode(line) << "\n";
        f.flush();
        if (!f.good())   // traitfix5（修复6）：磁盘满/IO 故障在这里现形
        {
            Log::GetLog()->warn("[ZeroARKTrait] orders journal WRITE FAILED (write/flush, disk full?)");
            if (okOut != nullptr) *okOut = false;
            return false;
        }
        if (okOut != nullptr) *okOut = true;
        return true;
    }

    // 通用状态行：`ORDER|<state>|...`（traitfix5：PENDING/意图行/终态都走这一份，字段格式单点维护）
    //   返回 false = 该行没有落盘（订单号空视为"无事可写"，返回 true）
    bool OrdersWriteState(const Job& j, const std::wstring& state, const std::wstring& note)
    {
        if (j.order.empty()) return true;
        // Guarded legacy terminal must be flushed before the independent target
        // guard is released. An uncertain append retains the guard.
        if (j.targetGuardKind=="LEGACY" && !j.targetGuardOwner.empty() && (state==L"DELIVERED" || state==L"REFUNDED")) {
            const bool durable=UiOrdersWriteDurable(j,state,note);
            if (!durable) return false;
            if(!CloseJobTargetGuard(j,true)) Log::GetLog()->warn("[ZeroARKTrait] legacy terminal saved but target guard release not confirmed");
            return true;
        }
        bool ok = false;
        OrdersAppendLine(L"ORDER|" + state + L"|" + j.order + L"|" + j.eos + L"|" + j.player + L"|" +
                         j.trait + L"|" + std::to_wstring(j.tier) + L"|" + std::to_wstring(j.cost) + L"|" +
                         std::to_wstring(j.id1) + L"|" + std::to_wstring(j.id2) + L"|" + note + L"|" + NowStamp(), &ok);
        return ok;
    }

    // UI orders require a durable intent before every external side effect.
    // Uses the existing WAL format and mutex so compaction cannot race the append.
    // False means callers must not perform the side effect; it does not prove the bytes are absent.
    bool UiOrdersWriteDurable(const Job& j, const std::wstring& state, const std::wstring& note)
    {
        auto safeField = [](const std::wstring& v) {
            return v.find_first_of(L"|\r\n") == std::wstring::npos;
        };
        if (j.order.empty() || j.eos.empty() || !safeField(j.order) || !safeField(j.eos) ||
            !safeField(j.player) || !safeField(j.trait) || !safeField(state) || !safeField(note)) return false;
        const std::wstring line = L"ORDER|" + state + L"|" + j.order + L"|" + j.eos + L"|" + j.player + L"|" +
            j.trait + L"|" + std::to_wstring(j.tier) + L"|" + std::to_wstring(j.cost) + L"|" +
            std::to_wstring(j.id1) + L"|" + std::to_wstring(j.id2) + L"|" + note + L"|" + NowStamp() + L"\n";
        const std::string bytes = AsaApi::Tools::Utf8Encode(line);
        if (bytes.empty() || bytes.size() > 65536) return false;
        std::lock_guard<std::mutex> lk(g_orders_mu);
        return UiDurableAppend(OrdersFilePath(), bytes);
    }

    // ②扣点成功、发货开始前：落一条 PENDING（此时订单号已生成、点已扣）
    bool OrdersMarkPending(const Job& j)
    {
        return OrdersWriteState(j, L"PENDING", L"-");
    }

    // ③启动扫描：读订单日志，同一订单号取最后一行【已知】状态（traitfix5 修复3 重写）
    //   严格校验：正式格式 12 字段 + 状态白名单 —— 原来只查"≥10 字段"，10/11 字段的截断行
    //   和任意未知状态行都会覆盖 last[oid]，把先前的 PENDING 静默"遮掉"（不再进恢复队列）。
    //   现在的分支行为：
    //     · 12 字段 + 已知状态   ⇒ 正常覆盖 last[oid]，并从订单号取序号更新 maxSeq（修复2 续号用）
    //     · 12 字段 + 未知状态   ⇒ 【不许覆盖】已知状态，并审计"发现未知状态行，保守按挂起处理"；
    //                              traitfix6（修复4）：凡出现过未知/损坏状态行的订单一律排除出
    //                              自动恢复（进 manual 桶交人工）—— 那条未知行可能是"拼错的
    //                              新意图"（如错写的 DELIVERING），旧 PENDING 若照旧自动恢复
    //                              就可能把副作用重做一遍 ⇒ 未知行 = 保守按挂起处理
    //     · 字段数不对/非 ORDER  ⇒ 计入 unknownLines（warn 汇总），不参与任何状态判定
    //     · 文件不存在           ⇒ 正常（从没有挂起过），不报警
    //     · 文件存在但打不开     ⇒ warn + 审计（权限/IO 故障），与"不存在"分开；恢复放弃并喊人
    struct PendingOrderRec
    {
        std::wstring oid, eos, player, trait, tier, cost, id1, id2;
        std::wstring lastState;   // traitfix8：该单最后一行【已知】状态（人工清单展示用；只在此单
                                  //   进人工桶/意图桶时填，进恢复队列的单不依赖它，不影响协议）
    };
    struct OrdersScanResult
    {
        bool exists = false;                      // 日志文件是否存在
        bool readable = false;                    // 存在且成功打开
        long long bytes = 0;                      // 文件字节数（压实阈值判断用）
        unsigned long long maxSeq = 0;            // 全文件见过的最大订单序号（修复2：跨重启续号）
        std::wstring maxSeqOid;                   // 拥有该序号的订单号（压实也要保它，否则序号会回退）
        std::vector<PendingOrderRec> pending;     // 最后一行已知状态 = PENDING（自动恢复）
        std::vector<PendingOrderRec> uncertain;   // = DELIVERING / REFUNDING / CHARGE_UNCLEAR（不许自动重做，交人工）
        std::vector<PendingOrderRec> manual;      // 只有未知状态行的订单（不自动恢复，交人工）
        std::set<std::wstring> tainted;           // traitfix6（修复4）：出现过未知/损坏状态行的订单
                                                  //   —— 一律排除出自动恢复（进 manual 桶，保守按挂起处理）
        long long unknownLines = 0;               // 未知/损坏行总数（warn 汇总用）
        std::set<std::wstring> corruptOnly;       // traitfix7（修复4）：所有行的订单号都形态损坏的
                                                  //   订单 —— 进了 tainted 但 last/unknownOnly 里没有
                                                  //   记录 ⇒ 单独记出来，恢复端汇总进人工清单
    };
    // 订单号 `PLUGIN-<tick取模>-<序号>`（traitfix6 修复5：严格校验完整形态才参与续号）
    //   要求：PLUGIN 前缀 + 两段非空十进制 + 无溢出，否则返回 false（调用方按损坏行处理）。
    //   原来只取最后一个'-'后的纯数字、不校验前缀与溢出 ⇒ 畸形/截断行会让最大序号偏小（撞号）。
    //   已知边界（源码解决不了，如实写明，不做跨进程协调机制）：
    //     · 同机两个插件实例并发 ⇒ g_order_seq 是进程内原子量，两实例会从同一最大值续起，
    //       tick 取模段相同便可能撞号 —— 需要部署纪律（单实例）兜住；
    //     · 订单日志被人工删除/截断 ⇒ 续号依据（历史最大序号）丢失，可能回退重用旧号
    //       —— 需要运维纪律（不手工动日志）兜住。
    bool OrdersSeqOfOid(const std::wstring& oid, unsigned long long* seqOut)
    {
        const wchar_t* pfx = L"PLUGIN-";
        const size_t pfxLen = 7;
        if (oid.compare(0, pfxLen, pfx) != 0) return false;
        size_t i = pfxLen;
        unsigned long long part[2] = { 0, 0 };
        for (int p = 0; p < 2; ++p)
        {
            if (i >= oid.size() || oid[i] < L'0' || oid[i] > L'9') return false;   // 段必须非空十进制
            unsigned long long v = 0;
            while (i < oid.size() && oid[i] >= L'0' && oid[i] <= L'9')
            {
                const unsigned long long d = (unsigned long long)(oid[i] - L'0');
                if (v > (~0ULL - d) / 10ULL) return false;                         // _wcstoui64 会溢出 ⇒ 拒收
                v = v * 10ULL + d;
                ++i;
            }
            part[p] = v;
            if (p == 0)
            {
                if (i >= oid.size() || oid[i] != L'-') return false;               // 两段之间必须正好一个'-'
                ++i;
            }
        }
        if (i != oid.size()) return false;   // 序号段之后还有别的字符 ⇒ 形态不对
        if (seqOut != nullptr) *seqOut = part[1];
        return true;
    }
    bool OrdersStateKnown(const std::wstring& s)
    {
        return s == L"PENDING" || s == L"DELIVERED" || s == L"REFUNDED" ||
               s == L"DELIVERING" || s == L"REFUNDING" ||
               s == L"CHARGE_UNCLEAR";   // traitfix-chargesym（P0-1）
    }

    //  traitfix-hardening2（①-2）：订单级幂等的【读取侧】—— 扫订单日志，返回某订单号
    //    【最后一行已知状态】。用途：退款前先看这单是不是已经退过（REFUNDED）或正处退款意图
    //    （REFUNDING），已退过绝不重复退 —— 这是从根上堵"重启重做"的硬手段（比只改状态更硬）。
    //    与 OrdersScanPending 同口径：只认 12 字段 + 白名单状态行；损坏/未知行不影响已识别的最后状态。
    //    返回空串 = 该订单在日志里没有任何已知状态行（没有挂起记录）。
    //    加 g_orders_mu：运行时（Tick 退款路径）可能与 OrdersAppendLine 的追加写并发，
    //    持同一把锁读，避免读到半行；本函数不调用任何持该锁的函数 ⇒ 无重入。
    std::wstring OrdersLastKnownState(const std::wstring& oid)
    {
        if (oid.empty()) return std::wstring();
        std::lock_guard<std::mutex> lk(g_orders_mu);
        const std::wstring pathW = OrdersFilePath();
        std::ifstream f(AsaApi::Tools::Utf8Encode(pathW).c_str(), std::ios::binary);
        if (!f.is_open()) return std::wstring();
        std::wstring last;
        std::string raw;
        while (std::getline(f, raw))
        {
            if (!raw.empty() && raw[raw.size() - 1] == '\r') raw.erase(raw.size() - 1);   // 兼容 CRLF
            const std::wstring w = AsaApi::Tools::Utf8Decode(raw);
            std::vector<std::wstring> f2;
            std::wstring cur;
            for (size_t i = 0; i < w.size(); ++i)
            {
                if (w[i] == L'|') { f2.push_back(cur); cur.clear(); }
                else cur += w[i];
            }
            f2.push_back(cur);
            if (f2.size() == 12 && f2[0] == L"ORDER" && f2[2] == oid && OrdersStateKnown(f2[1]))
                last = f2[1];
        }
        return last;
    }
    //  testentry：加一个可选路径参数 —— 生产调用一律不传（读正式订单日志，行为不变）；
    //   受控测试入口用独立临时文件跑同一份解析逻辑，绝不碰正式 ZeroARKTrait-orders.log。
    //  自测收口（2026-10-07）：新增可选 auditSink —— 生产调用一律不传（审计仍写正式
    //   trait_audit.log，行为逐位不变）；受控自测入口传入一个局部字符串 ⇒ 本函数内部所有审计
    //   改写进该串（随结果文件落盘），**绝不往正式审计追加**（原 S08 会往 trait_audit.log 加 2~3 行）。
    OrdersScanResult OrdersScanPending(const std::wstring& pathOverride = L"",
                                       std::wstring* auditSink = nullptr)
    {
        // 审计出口：sink 非空 ⇒ 写测试结果串；否则照旧写正式 trait_audit.log。
        auto auditLine = [&](const std::wstring& s) {
            if (auditSink != nullptr) *auditSink += L"[AUDIT-TEST] " + s + L"\n";
            else AuditLog(s);
        };
        OrdersScanResult res;
        const std::wstring pathW = pathOverride.empty() ? OrdersFilePath() : pathOverride;
        res.exists = GetFileAttributesW(pathW.c_str()) != INVALID_FILE_ATTRIBUTES;
        if (!res.exists) return res;              // 文件不存在 = 从没有挂起过（不报警）
        std::ifstream f(AsaApi::Tools::Utf8Encode(pathW).c_str(), std::ios::binary);
        if (!f.is_open())
        {
            // traitfix5（修复3）：权限/IO 故障与"没有挂起单"必须分开喊 —— 否则未结单无声消失
            Log::GetLog()->warn("[ZeroARKTrait] orders journal EXISTS but CANNOT OPEN: {}",
                                AsaApi::Tools::Utf8Encode(pathW));
            auditLine(L"订单日志存在但打不开（权限/IO 故障）| 未结订单无法自动恢复，需人工核对 " +
                      pathW);
            return res;                            // readable=false，RecoverPendingOrders 据此放弃并喊人
        }
        res.readable = true;
        f.seekg(0, std::ios::end);
        res.bytes = (long long)f.tellg();
        f.seekg(0, std::ios::beg);
        // key = 订单号 → (最后一行【已知】状态, 记录)。追加式日志：后面的已知状态行覆盖前面的
        std::map<std::wstring, std::pair<std::wstring, PendingOrderRec>> last;
        std::map<std::wstring, PendingOrderRec> unknownRec;   // 未知状态行能对出的记录（manual 桶候选）
        std::set<std::wstring> unknownOnly;                   // 从头到尾只有未知状态的 oid
        std::string raw;
        long long unknownAudited = 0;             // 未知行逐条审计最多 20 条，防刷屏；余量靠 warn 汇总
        while (std::getline(f, raw))
        {
            if (!raw.empty() && raw[raw.size() - 1] == '\r') raw.erase(raw.size() - 1);   // 兼容 CRLF
            const std::wstring w = AsaApi::Tools::Utf8Decode(raw);
            // 按'|'切：ORDER|state|oid|eos|player|trait|tier|cost|id1|id2|note|stamp
            std::vector<std::wstring> f2;
            std::wstring cur;
            for (size_t i = 0; i < w.size(); ++i)
            {
                if (w[i] == L'|') { f2.push_back(cur); cur.clear(); }
                else cur += w[i];
            }
            f2.push_back(cur);
            const bool isOrder = (f2.size() >= 3 && f2[0] == L"ORDER" && !f2[2].empty());
            // traitfix6（修复5）：序号只在订单号完整形态合法（PLUGIN-<tick取模>-<序号>、无溢出）
            //   时参与续号；形态不合法 ⇒ 计入损坏行并按修复4保守处理（taint 该订单）
            unsigned long long sq = 0;
            const bool seqOk = isOrder && OrdersSeqOfOid(f2[2], &sq);
            if (seqOk && sq > res.maxSeq) { res.maxSeq = sq; res.maxSeqOid = f2[2]; }
            if (isOrder && !seqOk)
            {
                ++res.unknownLines;
                res.tainted.insert(f2[2]);
                if (unknownAudited < 20)
                {
                    ++unknownAudited;
                    auditLine(L"发现订单号形态损坏的行（应为 PLUGIN-<tick取模>-<序号>）| 订单=" + f2[2] +
                              L" | 该行不参与续号与恢复判定，所属订单保守按挂起处理");
                }
                continue;
            }
            const bool shapeOk = (f2.size() == 12 && f2[0] == L"ORDER" && !f2[2].empty());
            if (!shapeOk || !OrdersStateKnown(f2[1]))
            {
                // traitfix5（修复3）：坏行/未知状态 —— 一律【不许覆盖】已知状态
                ++res.unknownLines;
                const std::wstring oid = isOrder ? f2[2] : L"";
                if (!oid.empty()) res.tainted.insert(oid);   // traitfix6（修复4）：taint ⇒ 排除出自动恢复
                if (!oid.empty() && last.count(oid) == 0)
                {
                    unknownOnly.insert(oid);
                    if (f2.size() >= 12)        // 字段够 ⇒ 记录可还原（交人工时能看清是哪单）
                    {
                        PendingOrderRec r;
                        r.oid = f2[2]; r.eos = f2[3]; r.player = f2[4]; r.trait = f2[5];
                        r.tier = f2[6]; r.cost = f2[7]; r.id1 = f2[8]; r.id2 = f2[9];
                        unknownRec[oid] = r;
                    }
                }
                if (unknownAudited < 20)
                {
                    ++unknownAudited;
                    auditLine(L"发现未知状态行，保守按挂起处理 | 订单=" + (oid.empty() ? std::wstring(L"(取不到)") : oid) +
                              L" | 该行不参与恢复判定（字段数=" + std::to_wstring(f2.size()) +
                              L" 状态=" + (f2.size() >= 2 ? f2[1] : L"?") + L"）");
                }
                continue;
            }
            PendingOrderRec r;
            r.oid = f2[2]; r.eos = f2[3]; r.player = f2[4]; r.trait = f2[5];
            r.tier = f2[6]; r.cost = f2[7]; r.id1 = f2[8]; r.id2 = f2[9];
            last[r.oid] = std::make_pair(f2[1], r);
            unknownOnly.erase(r.oid);   // 已知状态后来居上 ⇒ 不再算"只有未知状态"
        }
        long long taintedAudited = 0;   // traitfix6（修复4）：被 taint 的已知状态单，逐单审计最多 20 条
        for (std::map<std::wstring, std::pair<std::wstring, PendingOrderRec>>::iterator it = last.begin();
             it != last.end(); ++it)
        {
            // traitfix6（修复4）：凡出现过未知/损坏状态行的订单 ⇒ 一律排除出自动恢复，进 manual 桶。
            //   口径：未知行 = 保守按挂起处理 —— 宁可交人工，不盲重做。
            if (res.tainted.count(it->first) != 0)
            {
                res.manual.push_back(it->second.second);
                res.manual.back().lastState = it->second.first;   // traitfix8：人工清单要展示最后已知状态
                if (taintedAudited < 20)
                {
                    ++taintedAudited;
                    auditLine(L"订单出现过未知/损坏状态行，已排除出自动恢复（保守按挂起处理）| 订单=" +
                              it->first + L" | 最后一行已知状态=" + it->second.first + L" | 需人工核对");
                }
                continue;
            }
            if (it->second.first == L"PENDING") res.pending.push_back(it->second.second);
            else if (it->second.first == L"DELIVERING" || it->second.first == L"REFUNDING" ||
                     it->second.first == L"CHARGE_UNCLEAR")   // traitfix-chargesym（P0-1）：扣费提交不明
            {
                res.uncertain.push_back(it->second.second);
                res.uncertain.back().lastState = it->second.first;   // traitfix8：人工清单要展示
            }
        }
        for (std::set<std::wstring>::iterator it = unknownOnly.begin(); it != unknownOnly.end(); ++it)
        {
            std::map<std::wstring, PendingOrderRec>::iterator r = unknownRec.find(*it);
            res.manual.push_back(r != unknownRec.end() ? r->second : PendingOrderRec());
            res.manual.back().oid = *it;
            res.manual.back().lastState = L"(无已知状态行)";   // traitfix8：整单只有未知状态行
        }
        // traitfix7（修复4）：某订单所有行的订单号都形态损坏时（上方"订单号形态损坏"continue
        //   分支），它进了 tainted 但 last/unknownOnly 里没有记录 ⇒ 不进 manual 桶，恢复端原来
        //   只有逐行"订单号形态损坏"审计（20 条上限）可见。这里把这类订单单独记出来交恢复端
        //   汇总喊人。数据安全口径不变：不自动重做（它们本就不在 pending）、压实整单保留
        //   （在 tainted 集里）。
        for (std::set<std::wstring>::iterator it = res.tainted.begin(); it != res.tainted.end(); ++it)
        {
            if (last.count(*it) == 0 && unknownOnly.count(*it) == 0)
                res.corruptOnly.insert(*it);
        }
        if (res.unknownLines > 0)
            Log::GetLog()->warn("[ZeroARKTrait] orders journal: {} unknown/corrupt line(s) (first 20 audited)",
                                res.unknownLines);
        return res;
    }

    // ④traitfix5（修复4）+ traitfix6（修复1/4）：订单日志压实
    //   保留：未结单（PENDING/DELIVERING/REFUNDING/CHARGE_UNCLEAR）、出现过未知/损坏行的订单整单历史
    //   （修复4：未知/损坏行一条不丢，其所在订单一并保留）、maxSeqOid 的历史（续号锚点）；
    //   丢弃：已结单（DELIVERED/REFUNDED）不在保留集的历史行。
    //   替换顺序（修复1，可回退）：
    //     ① 原件改名为 .bak-compact-<时间戳>（原件内容此刻仍在盘上）
    //     ② tmp 改名为正式名
    //     ③ 成功后才删 .bak
    //     ②失败 ⇒ 把 .bak 改回来（原文件恢复）并审计"压实失败、原文件已恢复"；①失败 ⇒ 原文件原样。
    //   读入侧（in.bad()）与写出侧（out.good()）都查流状态 —— 读取中途 I/O 错误不得把
    //   残缺内容当完整文件替换原件。打开失败/写入失败一律 warn + 审计。
    //   已知边界：①与②之间进程崩溃 ⇒ 正式名暂缺但 .bak 在 —— Windows"rename 不许目标
    //   已存在"的语义下两步改名没有原子 exchange，这是能做到的上限；审计留痕 + 人工把
    //   .bak 改回正式名即可。
    //  ★ traitfix7（修复3）：本函数的加锁前提 —— 调用链唯一：Plugin_Init(:6314 附近) →
    //   RecoverPendingOrders → 这里，且 Plugin_Init 里这次调用【早于 Tick 注册】。此阶段
    //   命令回调/发货追加写都不活跃 ⇒ 原先不持 g_orders_mu 只靠这个时序成立。
    //   若日后把压实挪到运行时（Tick/命令回调里），必须继续持 g_orders_mu（本函数现在已显式
    //   持锁），否则会与 OrdersAppendLine 的追加写竞态：改名链半途（①②之间正式名暂缺）被
    //   并发追加 ⇒ 那行订单既不在 tmp 里、又随 .bak 被删 ⇒ 丢行。
    //   加锁安全性：调用链上没有已持 g_orders_mu 的路径 —— 持锁的只有 OrdersAppendLine /
    //   OrdersNoteNoJournal / OrdersTakeNoJournal 三处，本函数（及其上游 RecoverPendingOrders、
    //   AuditLog）都不调用它们 ⇒ 无同锁重入，也无反向嵌套。
    void OrdersCompactJournal(const OrdersScanResult& res)
    {
        std::lock_guard<std::mutex> lk(g_orders_mu);   // traitfix7（修复3）：见上方注释
        if (!res.readable) return;
        if (!g_cfg.orders_compact || g_cfg.orders_journal_max_mb <= 0) return;
        const long long maxBytes = (long long)g_cfg.orders_journal_max_mb * 1024LL * 1024LL;
        if (res.bytes <= maxBytes) return;
        std::set<std::wstring> keep;
        for (size_t i = 0; i < res.pending.size(); ++i) keep.insert(res.pending[i].oid);
        for (size_t i = 0; i < res.uncertain.size(); ++i) keep.insert(res.uncertain[i].oid);
        for (size_t i = 0; i < res.manual.size(); ++i) keep.insert(res.manual[i].oid);
        // traitfix6（修复4）：出现过未知/损坏行的订单整单保留（历史行一条不丢）
        for (std::set<std::wstring>::const_iterator it = res.tainted.begin(); it != res.tainted.end(); ++it)
            keep.insert(*it);
        if (!res.maxSeqOid.empty()) keep.insert(res.maxSeqOid);   // 续号锚点：即使已结也保最后一行
        const std::wstring srcW = OrdersFilePath();
        const std::wstring tmpW = srcW + L".tmp";
        std::ifstream in(AsaApi::Tools::Utf8Encode(srcW).c_str(), std::ios::binary);
        std::ofstream out(AsaApi::Tools::Utf8Encode(tmpW).c_str(), std::ios::trunc | std::ios::binary);
        if (!in.is_open() || !out.is_open())
        {
            // traitfix6（修复1）：打开失败不再只有 warn —— 补审计留痕
            Log::GetLog()->warn("[ZeroARKTrait] orders journal COMPACT skipped (cannot open src/tmp)");
            AuditLog(L"订单日志压实失败 | 打开源/临时文件失败 | 原文件未动 | 需人工检查");
            return;
        }
        std::string raw;
        long long kept = 0, dropped = 0;
        while (std::getline(in, raw))
        {
            if (!raw.empty() && raw[raw.size() - 1] == '\r') raw.erase(raw.size() - 1);
            const std::wstring w = AsaApi::Tools::Utf8Decode(raw);
            std::vector<std::wstring> f2;
            std::wstring cur;
            for (size_t i = 0; i < w.size(); ++i)
            {
                if (w[i] == L'|') { f2.push_back(cur); cur.clear(); }
                else cur += w[i];
            }
            f2.push_back(cur);
            // traitfix6（修复4）：未知/损坏行一条不丢 —— 不是"12 字段+已知状态"的行统统保留
            // traitfix7（修复5）：knownLine 补上"订单号非空"—— 12 字段+已知状态但订单号为空的行，
            //   扫描侧算损坏（shapeOk 要求 !f2[2].empty()），压实侧原算"已知"且不在 keep ⇒ 被丢，
            //   与"垃圾行一条不丢"的口径有半格出入。现在两侧口径一致：该行按损坏行保留。
            const bool knownLine = (f2.size() == 12 && f2[0] == L"ORDER" && OrdersStateKnown(f2[1]) &&
                                    !f2[2].empty());
            bool write = false;
            if (!knownLine) write = true;
            else if (keep.count(f2[2]) != 0) write = true;
            if (write) { out << raw << "\n"; ++kept; }
            else ++dropped;
        }
        const bool inOk = !in.bad();   // traitfix6（修复1）：读入侧流状态（读取中途 I/O 错误现形）
        in.close();
        out.flush();
        const bool outOk = out.good();
        out.close();
        if (!inOk || !outOk || kept + dropped == 0)
        {
            // traitfix6（修复1）：读入失败（in.bad）与写出失败同待遇 —— 原文件未动，删临时文件
            Log::GetLog()->warn("[ZeroARKTrait] orders journal COMPACT aborted (read/write failed), original untouched");
            AuditLog(L"订单日志压实失败 | 读取/写入流状态异常（读入I/O错误=" +
                     std::to_wstring(inOk ? 0 : 1) + L" 写出失败=" + std::to_wstring(outOk ? 0 : 1) +
                     L"）| 原文件未动 | 临时文件已删除");
            _wremove(tmpW.c_str());
            return;
        }
        // traitfix6（修复1）：可回退替换顺序（原来"先 _wremove 原件再 rename tmp"在删除成功
        //   而改名失败或两步间崩溃时会丢掉整份订单日志）。现在：
        //   ① 原件改名 .bak-compact-<时间戳>（内容仍在盘上）
        //   ② tmp 改名正式名；失败 ⇒ 把 .bak 改回来并审计"压实失败、原文件已恢复"
        //   ③ 成功后才删 .bak
        SYSTEMTIME st;
        GetLocalTime(&st);
        wchar_t ts[32];
        swprintf_s(ts, L"%04d%02d%02d-%02d%02d%02d",
                   st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        const std::wstring bakW = srcW + L".bak-compact-" + ts;
        if (_wrename(srcW.c_str(), bakW.c_str()) != 0)
        {
            Log::GetLog()->warn("[ZeroARKTrait] orders journal COMPACT FAILED (src->bak rename), original untouched, tmp removed");
            AuditLog(L"订单日志压实失败 | 原件改名 .bak 失败 | 原文件未动 | 需人工检查");
            _wremove(tmpW.c_str());
            return;
        }
        if (_wrename(tmpW.c_str(), srcW.c_str()) != 0)
        {
            if (_wrename(bakW.c_str(), srcW.c_str()) == 0)
            {
                Log::GetLog()->warn("[ZeroARKTrait] orders journal COMPACT FAILED (tmp->src rename), original RESTORED from .bak, tmp kept: {}",
                                    AsaApi::Tools::Utf8Encode(tmpW));
                AuditLog(L"订单日志压实失败、原文件已恢复 | tmp 改名失败，已把 .bak 改回正式名 | 临时文件保留=" +
                         tmpW + L" | 需人工处理");
            }
            else
            {
                Log::GetLog()->warn("[ZeroARKTrait] orders journal COMPACT FAILED and ROLLBACK FAILED - original content is in .bak: {}",
                                    AsaApi::Tools::Utf8Encode(bakW));
                AuditLog(L"订单日志压实失败且回滚失败 | 原件内容在 .bak，务必人工改回正式名 | 文件=" + bakW);
            }
            return;
        }
        _wremove(bakW.c_str());   // ③全部成功才删 .bak
        Log::GetLog()->info("[ZeroARKTrait] orders journal compacted: {} bytes -> kept {} lines, dropped {} settled lines",
                            res.bytes, kept, dropped);
        AuditLog(L"订单日志已压实 | 原 " + std::to_wstring(res.bytes) + L" 字节 | 保留 " +
                 std::to_wstring(kept) + L" 行（未结/未知/续号锚点） | 丢弃已结历史 " +
                 std::to_wstring(dropped) + L" 行");
        // 压实后仍超限 = 未结单堆得太多（比如数据库长期不通）⇒ 只能喊人，绝不丢未结单
        std::ifstream chk(AsaApi::Tools::Utf8Encode(srcW).c_str(), std::ios::binary);
        if (chk.is_open())
        {
            chk.seekg(0, std::ios::end);
            const long long nowBytes = (long long)chk.tellg();
            if (nowBytes > maxBytes)
            {
                Log::GetLog()->warn("[ZeroARKTrait] orders journal STILL {} bytes after compact (too many unresolved orders)", nowBytes);
                AuditLog(L"订单日志压实后仍超上限（" + std::to_wstring(nowBytes) +
                         L" 字节，未结单过多）| 需人工处理");
            }
        }
    }

    // ---------------------------------------------------- 词条中文名映射（v1.1）
    // 输入：中文/英文都认；输出：显示「中文(英文)」。内置表 = 官方中文名；旧简称可写 trait_names.ini 当别名。
    struct TraitNamePair { const wchar_t* cn; const wchar_t* en; };
    //  官方中文名（2026-09-18 实测自游戏内 HUD；v1.9.5 起改为官方名，旧简称走 trait_names.ini 当别名）
    const TraitNamePair kTraitNames[] = {
        { L"好斗", L"Aggressive" }, { L"爆发", L"Angry" },
        { L"健壮", L"Athletic" }, { L"放松", L"Carefree" },
        { L"寒冷", L"Cold" }, { L"胆怯", L"Cowardly" },
        { L"令人分心", L"Distracting" }, { L"日行性", L"Diurnal" },
        { L"易兴奋", L"Excitable" }, { L"快速学习", L"FastLearner" },
        { L"肉盾", L"Fatty" }, { L"干劲十足", L"Frenetic" },
        { L"巨人杀手", L"Giantslaying" }, { L"沉重打击", L"HeavyHitting" },
        { L"精英杀手", L"Kingslaying" }, { L"夜行性", L"Nocturnal" },
        { L"迟钝", L"Numb" }, { L"保护", L"Protective" },
        { L"快速打击", L"QuickHitting" }, { L"代谢缓慢", L"SlowMetabolism" },
        { L"高持久力", L"Sprinter" }, { L"水栖性", L"Swimmer" },
        { L"顽强", L"Tenacious" }, { L"嗜血", L"Vampiric" },
        { L"暖和", L"Warm" },
        // 搬运类（按资源分类的同族词条）
        { L"洞穴资源-减重", L"AberrantCarrier" }, { L"尸体资源-减重", L"CarcassCarrier" },
        { L"奇特资源-减重", L"ExoticCarrier" }, { L"废土资源-减重", L"ExtinctionCarrier" },
        { L"肉类资源-减重", L"MeatCarrier" }, { L"矿物资源-减重", L"MineralCarrier" },
        { L"植被资源-减重", L"PlantCarrier" }, { L"沙漠资源-减重", L"ScorchedCarrier" },
        // 遗传类（影响后代继承/突变概率）
        { L"食物-虚弱", L"InheritFoodFrail" }, { L"突变-食物", L"InheritFoodMutable" }, { L"食物-强壮", L"InheritFoodRobust" },
        { L"血量-虚弱", L"InheritHealthFrail" }, { L"突变-血量", L"InheritHealthMutable" }, { L"血量-强壮", L"InheritHealthRobust" },
        { L"近战-虚弱", L"InheritMeleeFrail" }, { L"突变-近战", L"InheritMeleeMutable" }, { L"近战-强壮", L"InheritMeleeRobust" },
        { L"氧气-虚弱", L"InheritOxygenFrail" }, { L"突变-氧气", L"InheritOxygenMutable" }, { L"氧气-强壮", L"InheritOxygenRobust" },
        { L"耐力-虚弱", L"InheritStaminaFrail" }, { L"突变-耐力", L"InheritStaminaMutable" }, { L"耐力-强壮", L"InheritStaminaRobust" },
        { L"负重-虚弱", L"InheritWeightFrail" }, { L"突变-负重", L"InheritWeightMutable" }, { L"负重-强壮", L"InheritWeightRobust" },
        // ---- 旧简称（兼容输入用；显示仍以官方名称为准，因为官方条目排在前面）----
        { L"愤怒", L"Angry" }, { L"耐寒", L"Cold" }, { L"胆小", L"Cowardly" },
        { L"扰敌", L"Distracting" }, { L"昼行", L"Diurnal" }, { L"肥胖", L"Fatty" },
        { L"狂乱", L"Frenetic" }, { L"屠巨", L"Giantslaying" }, { L"重击", L"HeavyHitting" },
        { L"屠王", L"Kingslaying" }, { L"夜行", L"Nocturnal" }, { L"麻木", L"Numb" },
        { L"护主", L"Protective" }, { L"速击", L"QuickHitting" }, { L"冲刺", L"Sprinter" },
        { L"游泳", L"Swimmer" }, { L"坚韧", L"Tenacious" }, { L"吸血", L"Vampiric" },
        { L"耐热", L"Warm" }, { L"异变搬运", L"AberrantCarrier" }, { L"尸体搬运", L"CarcassCarrier" },
        { L"奇物搬运", L"ExoticCarrier" }, { L"灭绝搬运", L"ExtinctionCarrier" }, { L"肉类搬运", L"MeatCarrier" },
        { L"矿物搬运", L"MineralCarrier" }, { L"植物搬运", L"PlantCarrier" }, { L"焦土搬运", L"ScorchedCarrier" },
        { L"食性劣化", L"InheritFoodFrail" }, { L"食性易变", L"InheritFoodMutable" }, { L"食性稳健", L"InheritFoodRobust" },
        { L"生命劣化", L"InheritHealthFrail" }, { L"生命易变", L"InheritHealthMutable" }, { L"生命稳健", L"InheritHealthRobust" },
        { L"近战劣化", L"InheritMeleeFrail" }, { L"近战易变", L"InheritMeleeMutable" }, { L"近战稳健", L"InheritMeleeRobust" },
        { L"氧气劣化", L"InheritOxygenFrail" }, { L"氧气易变", L"InheritOxygenMutable" }, { L"氧气稳健", L"InheritOxygenRobust" },
        { L"耐力劣化", L"InheritStaminaFrail" }, { L"耐力易变", L"InheritStaminaMutable" }, { L"耐力稳健", L"InheritStaminaRobust" },
        { L"负重劣化", L"InheritWeightFrail" }, { L"负重易变", L"InheritWeightMutable" }, { L"负重稳健", L"InheritWeightRobust" },
    };

    std::vector<std::pair<std::wstring, std::wstring>> g_extra_names;   // ini 覆盖（中文 -> 英文）

    // 中文 -> 英文内部名（找不到就当英文原样返回）
    std::wstring NormalizeTraitName(const std::wstring& in)
    {
        for (size_t i = 0; i < _countof(kTraitNames); ++i)
            if (_wcsicmp(in.c_str(), kTraitNames[i].cn) == 0) return kTraitNames[i].en;
        for (size_t i = 0; i < g_extra_names.size(); ++i)
            if (_wcsicmp(in.c_str(), g_extra_names[i].first.c_str()) == 0) return g_extra_names[i].second;
        return in;
    }

    // 英文内部名 -> 中文显示（找不到就返回英文）
    std::wstring DisplayTraitName(const std::wstring& en)
    {
        std::wstring base = en;
        const size_t lb = base.find(L'[');
        std::wstring tier;
        if (lb != std::wstring::npos) { tier = base.substr(lb); base = base.substr(0, lb); }

        std::wstring cn;
        for (size_t i = 0; i < _countof(kTraitNames); ++i)
            if (_wcsicmp(base.c_str(), kTraitNames[i].en) == 0) { cn = kTraitNames[i].cn; break; }
        if (cn.empty())
            for (size_t i = 0; i < g_extra_names.size(); ++i)
                if (_wcsicmp(base.c_str(), g_extra_names[i].second.c_str()) == 0) { cn = g_extra_names[i].first; break; }

        return cn.empty() ? en : (cn + L"(" + base + L")" + tier);
    }

    // 载入 zerotrait.ini（键=值；不存在则用默认值）
    void LoadConfig()
    {
        const std::wstring path = AsaApi::Tools::Utf8Decode(
            AsaApi::Tools::GetCurrentDir() + "/ArkApi/Plugins/ZeroARKTrait/zerotrait.ini");
        std::wifstream f(path.c_str());
        if (!f.is_open())
        {
            Log::GetLog()->info("[ZeroARKTrait] zerotrait.ini not found, using defaults");
            return;
        }
        std::wstring line;
        while (std::getline(f, line))
        {
            const std::wstring t = Trim(line);
            if (t.empty() || t[0] == L'#' || t[0] == L';') continue;
            const size_t eq = t.find(L'=');
            if (eq == std::wstring::npos) continue;
            const std::wstring k = Trim(t.substr(0, eq));
            //  traitfix8b（1）：值里的行内注释剥掉（` ;` / ` #` 起）—— 本文件全是数值/布尔键，
            //   没有自由文本值 ⇒ 剥注释不会伤到合法值
            const std::wstring v = StripInlineComment(Trim(t.substr(eq + 1)));
            if (k == L"near_radius")            g_cfg.near_radius = (float)_wtof(v.c_str());
            else if (k == L"id_search_radius")  g_cfg.id_search_radius = (float)_wtof(v.c_str());
            else if (k == L"scan_budget_per_tick") g_cfg.scan_budget = _wtoi(v.c_str());
            //  第三轮（R-05 残余）：搜索硬终局的两个配置（照 scan_budget_per_tick 的写法解析）
            else if (k == L"search_max_actors")  g_cfg.search_max_actors = _wtoi(v.c_str());
            else if (k == L"search_timeout_sec") g_cfg.search_timeout_sec = _wtoi(v.c_str());
            //  traitfix8b（1）：布尔严格解析 —— 非法值保持【该键的默认值】并记 warn，
            //   不再 fail-open（旧写法 `!(v=="0"||v=="false")` 把 garbage/no/带注释的 0 全当 true）
            else if (k == L"chat_query")
            {
                if (!ParseBoolStrict(v, g_cfg.chat_query))
                    Log::GetLog()->warn("[ZeroARKTrait] chat_query=[{}] is not a bool -> keeping default true",
                                        AsaApi::Tools::Utf8Encode(v));
            }
            else if (k == L"chat_cooldown_ms")  g_cfg.chat_cooldown_ms = _wtoi(v.c_str());
            else if (k == L"buy_request")
            {
                //  buy_request 是"允许玩家在游戏里下单"的开关，默认 false —— 绝不能 fail-open
                if (!ParseBoolStrict(v, g_cfg.buy_request))
                    Log::GetLog()->warn("[ZeroARKTrait] buy_request=[{}] is not a bool -> keeping default false",
                                        AsaApi::Tools::Utf8Encode(v));
            }
            else if (k == L"list_radius")       g_cfg.list_radius = (float)_wtof(v.c_str());
            else if (k == L"list_max")          g_cfg.list_max = _wtoi(v.c_str());
            //  traitfix4（R-14）：任务队列长度上限（可配置）
            else if (k == L"queue_max")         g_cfg.queue_max = _wtoi(v.c_str());
            //  traitfix5（R-03 修复4）：订单日志留存（压实开关 + 大小阈值，注释见 Config 定义处）
            else if (k == L"orders_compact")
            {
                //  traitfix8b（1）：同段第三个布尔，同款严格解析（默认 true）
                if (!ParseBoolStrict(v, g_cfg.orders_compact))
                    Log::GetLog()->warn("[ZeroARKTrait] orders_compact=[{}] is not a bool -> keeping default true",
                                        AsaApi::Tools::Utf8Encode(v));
            }
            else if (k == L"orders_journal_max_mb") g_cfg.orders_journal_max_mb = _wtoi(v.c_str());
        }
        if (g_cfg.scan_budget < 100) g_cfg.scan_budget = 100;
        //  第三轮（R-05 残余）：负数一律夹成 0（= 不限）；0 与正数照用
        if (g_cfg.search_max_actors < 0)  g_cfg.search_max_actors = 0;
        if (g_cfg.search_timeout_sec < 0) g_cfg.search_timeout_sec = 0;
        //  traitfix8j（2）：list_radius 原来只有下界钳制（< 500 抬到 500），没有上界 —— 它是
        //   `trait 龙` 不带半径时的默认值，同样会被 (int)radius 打进列表头（浮点转 int 超界 = UB），
        //   非有限值（nan/inf）连 "< 500" 这条钳都过不了（nan 的任何比较都是 false ⇒ 原样留到运行时）。
        //   非有限 ⇒ 回默认 8000 + 一条 Warn；有限但超上界 ⇒ 钳到 1e8（与 traitfix8i（3）/本批
        //   聊天入口同一口径）；下界钳制照旧不动。
        if (!std::isfinite(g_cfg.list_radius))
        {
            Log::GetLog()->warn("[ZeroARKTrait] list_radius=[{}] is not a finite number -> using default 8000",
                                g_cfg.list_radius);
            g_cfg.list_radius = 8000.f;
        }
        else if (g_cfg.list_radius > 100000000.f)
        {
            Log::GetLog()->warn("[ZeroARKTrait] list_radius=[{}] is above the 1e8 cm cap -> clamping to 100000000",
                                g_cfg.list_radius);
            g_cfg.list_radius = 100000000.f;
        }
        if (g_cfg.list_radius < 500.f) g_cfg.list_radius = 500.f;
        if (g_cfg.list_max < 1)   g_cfg.list_max = 1;
        if (g_cfg.list_max > 40)  g_cfg.list_max = 40;
        //  traitfix4（R-14）：非法/未配置一律回默认 64（<1 或解析失败都落 0 ⇒ 兜底）
        if (g_cfg.queue_max < 1)
        {
            if (g_cfg.queue_max != 64)
                Log::GetLog()->warn("[ZeroARKTrait] queue_max={} is invalid -> using default 64", g_cfg.queue_max);
            g_cfg.queue_max = 64;
        }
        if (g_cfg.queue_max > 100000) g_cfg.queue_max = 100000;
        //  traitfix5（修复4）：阈值非法（负数/解析失败落 0 视为"未配置默认"不对 —— 0 本身是合法的
        //    "永不压实"）⇒ 只有负数夹成 0；布尔开关照 chat_query 的口径解析
        if (g_cfg.orders_journal_max_mb < 0) g_cfg.orders_journal_max_mb = 0;
        Log::GetLog()->info("[ZeroARKTrait] config: near={} id_search={} budget/tick={} search_max_actors={} search_timeout_sec={} chat_query={} buy_request={} list_radius={} list_max={} queue_max={} orders_compact={} orders_journal_max_mb={}",
                            g_cfg.near_radius, g_cfg.id_search_radius, g_cfg.scan_budget,
                            g_cfg.search_max_actors, g_cfg.search_timeout_sec,
                            g_cfg.chat_query, g_cfg.buy_request, g_cfg.list_radius, g_cfg.list_max,
                            g_cfg.queue_max, (int)g_cfg.orders_compact, g_cfg.orders_journal_max_mb);
    }

    //  traitfix4（R-14）：g_jobs 的【统一入队口】—— 所有 push_back 一律走这里，
    //   带长度上限（queue_max，zerotrait.ini 可配，默认 64）。
    //   返回 true = 已入队；false = 队列已满被拒（err 带回给调用者的拒绝文案；
    //   调用方还必须写审计，见各调用点）。
    //  自测收口（2026-10-07）：新增可选 queueMaxOverride（默认 -1 = 用 g_cfg.queue_max）。
    //   生产调用一律不传（读全局配置，行为逐位不变）；受控自测入口传 0 直接验证"上限边界"，
    //   **不再临时改 g_cfg.queue_max 全局**（其它线程读它不加锁 ⇒ 原来构成数据竞争）。
    bool EnqueueJob(const Job& j, std::wstring* err, int queueMaxOverride = -1)
    {
        std::lock_guard<std::mutex> lock(g_mu);
        const int qmax = (queueMaxOverride >= 0) ? queueMaxOverride : g_cfg.queue_max;
        if ((int)g_jobs.size() >= qmax)
        {
            if (err != nullptr)
                *err = L"ERR: 任务排队已满（上限 " + std::to_wstring(qmax) +
                       L"），排太多、稍后再试";
            return false;
        }
        g_jobs.push_back(j);
        return true;
    }

    // 载入 trait_names.ini（每行 中文=英文；# 开头为注释）
    // 必须按 **UTF-8 字节**读再 Utf8Decode —— 原来用 std::wifstream 会把 UTF-8 中文
    //   当成"一个字节一个 wchar_t"，内存里变成乱码，中文别名**永远匹配不上**（英文别名才碰巧能用）。
    void LoadTraitNames()
    {
        g_extra_names.clear();
        const std::wstring path = AsaApi::Tools::Utf8Decode(
            AsaApi::Tools::GetCurrentDir() + "/ArkApi/Plugins/ZeroARKTrait/trait_names.ini");
        std::ifstream f(AsaApi::Tools::Utf8Encode(path).c_str(), std::ios::binary);
        if (!f.is_open()) return;

        std::string raw;
        while (std::getline(f, raw))
        {
            if (raw.size() >= 3 && (unsigned char)raw[0] == 0xEF
                && (unsigned char)raw[1] == 0xBB && (unsigned char)raw[2] == 0xBF)
                raw = raw.substr(3);                      // 跳过 UTF-8 BOM
            const std::wstring t = Trim(AsaApi::Tools::Utf8Decode(raw));
            if (t.empty() || t[0] == L'#' || t[0] == L';') continue;
            const size_t eq = t.find(L'=');
            if (eq == std::wstring::npos) continue;
            const std::wstring cn = Trim(t.substr(0, eq));
            const std::wstring en = Trim(t.substr(eq + 1));
            if (!cn.empty() && !en.empty()) g_extra_names.push_back(std::make_pair(cn, en));
        }
        Log::GetLog()->info("[ZeroARKTrait] trait_names.ini loaded: {} entries", g_extra_names.size());
    }

    // ============================================================
    // 新增：词条商店的价目表 / 恐龙价值表 / 设置三份配置
    //   设计约束：
    //     「插件除了 asaapi 的那个官方权限插件和 modui 以外，不要有其他依赖项，
    //       能配置的都放到配置文件」
    //   ⇒ 所以**价格、物种系数、等级系数、点数来源全部外置**，
    //     别人拿到插件只要改 ini 就能用，且**不引入任何第三方插件依赖**。
    //   文件（UTF-8，**必须按字节读**，中文才不会乱码 —— 同 LoadTraitNames 的教训）：
    //     ZeroARKTrait-价目表.ini      每行：词条中文名=基础价
    //     ZeroARKTrait-恐龙价值表.ini   每行：物种名=价值系数   （物种名可用中/英，模糊匹配）
    //     ZeroARKTrait-设置.ini         键=值：tier1/tier2/tier3 系数、points_mode、points_cmd…
    // ============================================================
    static std::vector<std::pair<std::wstring, double>> g_shop_price_table;  // 词条名 → 基础价
    static std::vector<std::pair<std::wstring, double>> g_shop_species_table; // 蓝图路径 → 价值系数
    static std::map<std::wstring, double> g_shop_species_map;                 // lower(蓝图路径) → 价值系数（精确匹配）
    struct SpeciesI18nEntry
    {
        std::wstring en;
        std::wstring zh;
        std::wstring variant_en;
        std::wstring variant_zh;
    };
    static std::map<std::wstring, SpeciesI18nEntry> g_species_i18n;           // lower(蓝图路径) → 中英显示名
    //  修复（R-12）+ 本轮再修：species.ini 里的 `default` 是否兜底，改由设置开关控制：
    //   use_species_default（ZeroARKTrait-settings.ini，默认 0）
    //     0 = 默认 = 主人 2026-10-01 口径：没写系数的龙一律拒买（default 行写了也不生效）
    //     1 = default 行生效：未列物种按 default 兜底
    //   g_shop_species_default 仍照常解析并存值（-1 = 没配），只是用不用看开关（三处判断同源）；
    //   <0 = 没配 default ⇒ 未列物种没有兜底、一律拒买（SpeciesCoefHit 不命中）
    static double g_shop_species_default = -1.0;
    static int    g_species_use_default  = 0;
    //  系数可选区间（species_coef_min / species_coef_max，未写或写 0 = 该侧不启用）：
    //   默认两侧都不启用 ⇒ 只拒非正数/非有限值，任何正系数照收（0.1125、3.0 这类现役档位不再被误杀）
    static double g_species_coef_min = 0.0;
    static double g_species_coef_max = 0.0;
    static double g_shop_tier_coef[3] = { 1.0, 1.5, 2.0 };                   // 1级/2级/3级
    static std::wstring g_shop_points_mode = L"push";   // push（RCON 推）| db（插件自己读数据库）
    static std::wstring g_shop_points_cmd;              // （保留）cmd 模式要执行的命令
    static int g_shop_points_cmd_seconds = 30;
    // mod 数据下发周期（秒）—— 之前硬编码 30 秒，玩家按 F2 后要等半分钟才见数据
    static int g_shop_push_seconds = 5;
    // 面板开合键（可配置，默认 F2）——  插件把它随数据推给客户端 mod，
    //   mod 存成变量后再用它做按键判断（ArkShopUI 的 UiKey 就是这个思路）
static std::wstring g_shop_ui_key = L"F2";
static bool g_shop_ui_key_emit = true;
static bool g_shop_ui_buff_icon = true;

    //  prices3sw（2026-10-07）：面板协议里 `||PRICES3|` 与 `||TIERS|` 两段的发出开关（默认 0 = 不发）。
    //   依据：只读资产扫描（_trait_hy4_review.md §2 + _modassets_dig_A.md / _modassets_dig_B.md）
    //   在 ZeroTraitUI 全部 10 个资产里对这两段**零消费者**（四套口径零命中 + 正向对照有效）；
    //   面板的价靠插件 `RunQuoteJob` 推的 `Text_Selection=…|PRICE=<价>` 显示。
    //     emit_prices3=0（默认）⇒ 不再拼 `||PRICES3|…`（省掉那三连乘与取整）
    //     emit_tiers =0（默认）⇒ 不再拼 `||TIERS|1=…|2=…|3=…`
    //     置 1 ⇒ 行为与加开关前**逐位一致**（供旧版/第三方客户端或需要回退时用）。
    //   ⚠ `||TIERCOEF|` 段**不受本开关影响** —— 它是面板当前唯一在用的层级系数通道（资产 3 命中）。
    static int g_emit_prices3 = 0;
    static int g_emit_tiers   = 0;
    //  "因开关而没发出去"只在进程内各记一条日志（每推送周期都记会刷屏）
    static std::atomic<bool> g_emit_prices3_suppress_logged{ false };
    static std::atomic<bool> g_emit_tiers_suppress_logged{ false };

    // 进服提醒（照 EnhancedHLNA 的做法：玩家上线/重登后主动发一条聊天提示）
    //   -settings.ini 里：join_tip=1/0 开关；join_tip_delay=<秒> 延迟（等玩家加载完再发）
    static bool g_shop_join_tip = true;
    static int  g_shop_join_tip_delay = 8;
static std::map<std::wstring, unsigned long long> g_join_tip_due;   // eos -> 到点该发的 tick
    static ShopSession::Owners g_shop_owners;
    static ShopSession::ColdStatus g_cold_status;

    // 点数数据库（points_mode=db 时用；全部来自配置文件）
    static std::wstring g_db_host  = L"";
    static int          g_db_port  = 3306;
    static std::wstring g_db_user  = L"";
    static std::wstring g_db_pass  = L"";
    static std::wstring g_db_name  = L"";
    static std::wstring g_db_table = L"arkshopplayers";
    static std::wstring g_db_key   = L"EosId";
    static std::wstring g_db_val   = L"Points";
    static int          g_db_refresh_seconds = 20;      // 同一玩家的缓存有效期
    // v1.24.0：点数流水（ledger）—— 每笔扣费/退费往库里写一行，事后能逐笔对账
    //   口径与赞助那笔完全一致（同一张表 arkshoplogtransactions）：
    //     TotalPrice 负数 = 扣点、正数 = 退点 ⇒ SUM(TotalPrice) 就是该玩家的净变化 ✓
    static bool         g_ledger_enabled    = true;                        // ledger_enabled=0 关掉
    static std::wstring g_ledger_table      = L"arkshoplogtransactions";
    static std::wstring g_server_tag;                                      // server_tag（空=按目录推导服名）
    static bool         g_ledger_table_ready = false;                      // 本进程内是否已建过表
    // 没有 ArkShop 的服也能用
    static bool         g_db_auto_create = true;        // 没库/没表就自己建（尽力）
    static bool         g_db_auto_insert = true;        // 查不到玩家就自动建档（0 点）
    //  trait25fix F2：RCON 回执交法 —— rcon_wire=auto（-1，按本机码页实测）/ plain / bytes / full
    enum RconWireMode
    {
        RCON_WIRE_PLAIN      = 0,   // 原样把 UTF-16 交给引擎
        RCON_WIRE_UTF8_BYTES = 1,   // UTF-8 的每个字节塞成一个宽字符
        RCON_WIRE_FULLWIDTH  = 2,   // 高字节塞成 0xFF00+字节（对称于入站那条乱码还原）
    };
    static int          g_rcon_wire_cfg = -1;
    static int          g_rcon_wire_mode = RCON_WIRE_PLAIN;   // 起服时 RconWireDetect 定下来的实际交法
    static bool         g_db_table_ready = false;       // 本进程内是否已确保过表
    // 缓存：EOS ID → (点数, 取到的时刻)
    static std::map<std::wstring, std::pair<int, DWORD>> g_db_points_cache;
    static std::mutex   g_db_mu;
    // 线程修复（问题三）：DB 连不上后的【退避截止时刻】——
    //   原来失败结果不进缓存，游戏线程每个推送周期都会真连一次（connect 卡 5 秒）⇒ 服务器被拖死。
    //   现在失败后 30 秒内所有 DB 调用直接走降级，不再反复重试。
    static unsigned long long g_db_fail_until = 0;
    static bool DbBackoffOpen()   // true = 退避已过期，允许尝试连接
    {
        std::lock_guard<std::mutex> lock(g_db_mu);
        return GetTickCount64() >= g_db_fail_until;
    }
    static void DbBackoffMark()   // 标记"刚失败"，30 秒内不再碰数据库
    {
        std::lock_guard<std::mutex> lock(g_db_mu);
        g_db_fail_until = GetTickCount64() + 30000ULL;
    }

    // 把宽串转成窄串（MySQL 协议都是窄字节；库/账号/密码本来就只有 ASCII）
    std::string Narrow(const std::wstring& w)
    {
        if (w.empty()) return std::string();
        int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
        if (n <= 0) return std::string();
        std::string s((size_t)n, 0);
        WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
        return s;
    }

    // ============================ v1.24.0：点数流水（ledger） ============================
    //   为什么要它：`arkshopplayers` 只有余额(Points) + 累计消费(TotalSpent) 两列，
    //   一笔一笔花在哪**没有任何记录**（游戏内消费连 ArkShop 自己都不写日志表）；
    //   而赞助那笔走的是 `arkshoplogtransactions` ⇒ 词条消费也写同一张表、同一口径 ✓
    //     ItemName：TRAIT-BUY <订单号> <英文词条名>[层级]   /   TRAIT-REFUND <订单号>
    //     ServersId：服名（server_tag 优先，否则按工作目录推导，如 TheIsland）
    //   铁律：**写失败只记日志，绝不影响扣费/发货主流程** ✓

    // SQL 字面量：转义 ' 与 \，丢掉控制字符，并按宽字符截断（避免超长/半个汉字）
    std::string SqlLit(const std::wstring& w, size_t maxw = 180)
    {
        const std::wstring s = (w.size() > maxw) ? w.substr(0, maxw) : w;
        const std::string n = Narrow(s);
        std::string o;
        o.reserve(n.size() + 2);
        o += '\'';
        for (size_t i = 0; i < n.size(); ++i)
        {
            if (n[i] == '\'')                       o += "''";
            else if (n[i] == '\\')                  o += "\\\\";
            else if ((unsigned char)n[i] < 0x20)    o += ' ';
            else                                    o += n[i];
        }
        o += '\'';
        return o;
    }

    //  traitfix-chargesym2（残留③）：余额读数的【唯一】一份宽整数解析 —— strtoll + endp/ERANGE
    //   + 0..INT_MAX 闸。traitfix-chargesym（P2-5）当时只把【扣费侧】换了口径，退款侧
    //   （RefundPointsDb 成功后回读余额）留了 atoi：非数字前缀静默当 0、超 int 未定义 ⇒
    //   两侧对同一个 SELECT 出来的值给出不同结局，是"静默读成 0"的那一路。现在：
    //     · ChargePoints（扣费前置校验）与 RefundPointsDb（退款后回读）都调这里，别的解析点同理；
    //     · 返回 false = 这个值不是可信余额（空串/非数字/超范围）⇒ 调用方【不许当 0 用】：
    //       扣费侧拒单（"查点数失败（余额值异常）"），退款侧不写 nowOut、warn 一声明确可见。
    //   合法输入（纯十进制且落在 0..INT_MAX）行为与扣费侧原实现逐位一致。
    bool ParseBalanceInt(const std::string& raw, int* out)
    {
        errno = 0;
        char* endp = nullptr;
        const long long v = std::strtoll(raw.c_str(), &endp, 10);
        if (endp == raw.c_str() || *endp != '\0' || errno == ERANGE ||
            v < 0 || v > (long long)INT_MAX)
            return false;
        if (out != nullptr) *out = (int)v;
        return true;
    }

    // 流水里的服名：server_tag 优先；否则取工作目录倒数第 4 段
    //   例：D:\ASAServer\TheIsland\ShooterGame\Binaries\Win64 ⇒ TheIsland
    std::wstring ServerTag()
    {
        if (!g_server_tag.empty()) return g_server_tag;
        const std::wstring d = AsaApi::Tools::Utf8Decode(AsaApi::Tools::GetCurrentDir());
        std::vector<std::wstring> parts;
        std::wstring cur;
        for (size_t i = 0; i < d.size(); ++i)
        {
            if (d[i] == L'\\' || d[i] == L'/') { if (!cur.empty()) { parts.push_back(cur); cur.clear(); } }
            else                                cur += d[i];
        }
        if (!cur.empty()) parts.push_back(cur);
        if (parts.size() >= 4) return parts[parts.size() - 4];
        return L"TRAIT";
    }

    // 流水表建表 SQL —— 全文件唯一一份（LedgerEnsureTable 用它，别处不再抄一遍）
    //   列名/语义与 ArkShop 的 arkshoplogtransactions 一致：TotalPrice 负数=扣点、正数=退点
    std::string LedgerCreateDdl(const std::string& tbl)
    {
        return "CREATE TABLE IF NOT EXISTS `" + tbl + "` ("
               "`Id` INT NOT NULL AUTO_INCREMENT,"
               "`EosId` VARCHAR(50) NOT NULL,"
               "`ItemName` VARCHAR(255) NOT NULL,"
               "`ItemAmount` INT DEFAULT 1,"
               "`TotalPrice` INT DEFAULT 0,"
               "`ServersId` VARCHAR(100) NOT NULL DEFAULT '',"
               "`BuyerDate` DATETIME DEFAULT CURRENT_TIMESTAMP,"
               "PRIMARY KEY (`Id`), KEY `idx_eosid` (`EosId`)) ENGINE=InnoDB DEFAULT CHARSET=utf8";
    }

    // 确保流水表存在（auto_create=1 才动手；CREATE TABLE IF NOT EXISTS，已有表原样不动）
    //   在连接上执行，由调用方负责连接。成功置 g_ledger_table_ready ⇒ 本进程后续不再重复建。
    //   trait25fix F1：建表时机从"只有扣费写失败那一次才补建"改成
    //     ① EnsureDbTable（第一次点数读写）里随 arkshopplayers 一起建
    //     ② LedgerTail（`Trait 流水` 读路径）在表还没建过时先建再查
    //     ③ LedgerAppend 写失败时补建（原有兜底，保留）
    bool LedgerEnsureTable(minimysql::Conn& c)
    {
        if (g_ledger_table_ready) return true;
        if (!DbAutoCreatePolicy::MayCreateLedger(g_db_auto_create)) return false;
        std::string e;
        if (!c.Exec(LedgerCreateDdl(Narrow(g_ledger_table)), e))
        {
            Log::GetLog()->warn("[ZeroARKTrait] ledger auto_create: CREATE TABLE `{}` failed: {}",
                                AsaApi::Tools::Utf8Encode(g_ledger_table), e);
            return false;
        }
        g_ledger_table_ready = true;
        Log::GetLog()->info("[ZeroARKTrait] ledger auto_create: table `{}` ready",
                            AsaApi::Tools::Utf8Encode(g_ledger_table));
        return true;
    }

    // 写一行流水（delta：负数=扣点、正数=退点）。失败只记日志 ⇒ 返回 false 也不影响主流程 ✓
    bool LedgerAppend(const std::wstring& eos, const std::wstring& item, int delta)
    {
        if (!g_ledger_enabled || eos.empty()) return false;
        if (g_db_host.empty())                return false;
        if (!DbBackoffOpen()) return false;   // 线程修复：退避期内直接放弃（失败本来也只记日志）
        minimysql::Conn c;
        std::string e;
        if (!c.Open(Narrow(g_db_host), g_db_port, Narrow(g_db_user), Narrow(g_db_pass), Narrow(g_db_name), e))
        {
            DbBackoffMark();
            Log::GetLog()->warn("[ZeroARKTrait] ledger: db connect failed: {}", e);
            return false;
        }
        const std::string tbl = Narrow(g_ledger_table);
        const std::string sql = "INSERT INTO `" + tbl + "` (`EosId`,`ItemName`,`ItemAmount`,`TotalPrice`,`ServersId`)"
                                " VALUES (" + SqlLit(eos, 50) + "," + SqlLit(item, 180) + ",1," +
                                std::to_string(delta) + "," + SqlLit(ServerTag(), 90) + ")";
        if (c.Exec(sql, e))
        {
            Log::GetLog()->info("[ZeroARKTrait] ledger + {} {}", delta, AsaApi::Tools::Utf8Encode(item));
            return true;
        }
        // 表不存在（别人的服上没这张表）⇒ 建一次再重试；仍失败就只记日志 ✓
        if (!g_ledger_table_ready && LedgerEnsureTable(c) && c.Exec(sql, e))
        {
            Log::GetLog()->info("[ZeroARKTrait] ledger table created, row written ({})", AsaApi::Tools::Utf8Encode(item));
            return true;
        }
        Log::GetLog()->warn("[ZeroARKTrait] ledger insert failed: {}", e);
        return false;
    }

    // 读最近 n 条流水（只读；whoEos 为空 = 全服最近 n 条）
    //   用 GROUP_CONCAT 一次取回多行 —— MiniMysql 只有 QueryOne（单行单列）✓
    //   注意 GROUP_CONCAT 默认上限 1024 字节 ⇒ 条数封顶 20，避免被静默截断 ✓
    std::wstring LedgerTail(const std::wstring& whoEos, int n)
    {
        if (!g_ledger_enabled) return L"ERR: ledger disabled (ledger_enabled=0)";
        if (g_db_host.empty()) return L"ERR: db_host not configured";
        if (n < 1)  n = 1;
        if (n > 20) n = 20;
        minimysql::Conn c;
        std::string e;
        if (!c.Open(Narrow(g_db_host), g_db_port, Narrow(g_db_user), Narrow(g_db_pass), Narrow(g_db_name), e))
            return L"ERR: db connect failed: " + AsaApi::Tools::Utf8Decode(e);
        //  trait25fix F1：读路径也确保流水表存在 —— 原来表只在"扣费写失败那一次"才补建，
        //   全新库上 `Trait 流水` 稳定报 Table ... doesn't exist（与指南"会自动建"不符）
        if (!g_ledger_table_ready) LedgerEnsureTable(c);
        const std::string where = whoEos.empty() ? std::string() : (" WHERE `EosId`=" + SqlLit(whoEos, 50));
        const std::string sql =
            "SELECT GROUP_CONCAT(line SEPARATOR '\\n') FROM (SELECT CONCAT("
            "DATE_FORMAT(`BuyerDate`,'%m-%d %H:%i'),' | ',LEFT(`EosId`,8),' | ',`ItemName`,' | ',`TotalPrice`"
            ") AS line FROM `" + Narrow(g_ledger_table) + "`" + where +
            " ORDER BY `Id` DESC LIMIT " + std::to_string(n) + ") t";
        std::string out;
        if (!c.QueryOne(sql, out, e))
            return L"ERR: " + AsaApi::Tools::Utf8Decode(e);
        if (out.empty()) return L"没有流水记录（或这条流水表还是空的）";
        return AsaApi::Tools::Utf8Decode(out);
    }

    //  traitfix-hardening2（①）：DB 退款的三种结局 —— 供调用方区分"确定没退成（可安全重试）"
    //    与"发出去了但没拿到应答（提交结果不明，绝不能自动重做）"。
    //    traitfix-chargesym（P0-1）：扣费侧【共用】这一份枚举与下面的判定函数 ——
    //    "Exec==false 意味着什么"这个口径全文件只写一处，扣/退两边不许各写一套。
    //    背景：MiniMysql::Conn::Exec 返回 false 只说明"没拿到成功的 OK 包"，不等于"数据库没提交"
    //    —— UPDATE 可能已提交而 OK 响应在网络/套接字上丢失。这时若退回 PENDING，
    //    下次启动自动重试会【重复加点】。
    //  traitfix-chargesym（P0-1）：扣费侧【直接复用】这一份枚举 —— 名字里的 Refund 是历史包袱，
    //    语义是"一次 DB 写操作的三种结局"。不复制一份 ChargeDbOutcome：判定口径必须只有一处。
    enum class RefundDbOutcome
    {
        Ok,             // 退款已提交（affected==1），点数确实加回
        NotCommitted,   // 确定没提交（连不上/命令没发出去/服务器明确 ERR/影响 0 行）⇒ 退回 PENDING 重试安全
        UnknownCommit,  // 已发出但没拿到（可解析的）应答（超时/空响应/OK 包坏）⇒ 提交结果不明，绝不自动重做
    };

    //  traitfix-hardening2（①）：把 MiniMysql 的失败串归成"确定未提交" vs "提交不明"。
    //    traitfix-chargesym（P0-1）：这是【扣费与退款共用】的唯一一份判定 —— 两侧都不许再写自己的版本。
    //    判据来自 MiniMysql.h 里 Exec 的失败返回（本轮不改 MiniMysql.h）：
    //      "not connected"      —— 连接根本没建立，命令没发
    //      "send failed"        —— 命令没完整发出去（服务器不会执行不完整命令 ⇒ 未提交）
    //      "server error: ..."  —— 服务器明确回 ERR 包（语法/约束错），UPDATE 未提交
    //    其余（"recv header failed/timeout"、"recv payload failed"、"empty response"、
    //      "unexpected response for non-select"、"bad OK packet"）都发生在"命令已发出"之后
    //      ⇒ 一律按提交不明（保守：宁可交人工，也不重复退）。
    bool DbErrMeansNotCommitted(const std::string& e)
    {
        return e == "not connected" ||
               e == "send failed" ||
               e.compare(0, 13, "server error:") == 0;
    }

    // db 模式退费：把点数加回去（与 ChargePoints 的 db 分支对称）
    //   2026-09-30 修：以前 db 模式**只报错、不退**（玩家白扣点，得人工补）⚠
    //   traitfix-hardening2（①）：新增结局出参，把"失败"细分成 确定未提交 / 提交不明
    //     （调用方据此决定能否退回 PENDING 自动重试）。
    //  traitfix-chargesym2（残留①）：outcome 改为【必传】（原先带 =nullptr 默认，漏传一次
    //     就等于把"提交不明"静默丢掉 ⇒ 又回到丢点那条路）；且初值取保守的 UnknownCommit：
    //     只有【确定没提交】的出口（参数没发、没连上、服务器 ERR、影响 0 行）才降级成
    //     NotCommitted，终局成功写 Ok —— 任何新增/漏判的分支都会停在"待人工"而不是"放过"。
    bool RefundPointsDb(const std::wstring& eos, int cost, int* nowOut, std::wstring* err,
                        RefundDbOutcome* outcome)
    {
        *outcome = RefundDbOutcome::UnknownCommit;   // 默认保守：算"提交不明"
        if (cost <= 0 || eos.empty())
        {
            *outcome = RefundDbOutcome::NotCommitted;   // 参数问题：根本没发
            return false;
        }
        if (!DbBackoffOpen())                  // 线程修复：退避期内直接按"连不上"处理
        {
            if (err) *err = L"数据库连不上";
            *outcome = RefundDbOutcome::NotCommitted;   // 没连上 = 没发
            return false;
        }
        minimysql::Conn c;
        std::string e;
        if (!c.Open(Narrow(g_db_host), g_db_port, Narrow(g_db_user), Narrow(g_db_pass), Narrow(g_db_name), e))
        {
            DbBackoffMark();
            if (err) *err = L"数据库连不上";
            *outcome = RefundDbOutcome::NotCommitted;   // 没连上 = 没发
            return false;
        }
        const std::string tbl = Narrow(g_db_table), kcol = Narrow(g_db_key), vcol = Narrow(g_db_val);
        const std::string key = SqlLit(eos, 50);
        //  修复（R-01③）：退款也必须凭 affected rows 确认真更新到了目标行（恰好 1 行）——
        //   为 0 说明库里根本没有这个玩家的点数行 ⇒ 不能记账成"已退款"
        unsigned long long affected = 0;
        if (!c.Exec("UPDATE " + tbl + " SET " + vcol + " = " + vcol + " + " + std::to_string(cost) +
                    " WHERE " + kcol + " = " + key, affected, e))
        {
            //  traitfix-hardening2（①）：只有"确定没提交"才归 NotCommitted；其余（超时/无应答/坏包）
            //   一律 UnknownCommit —— 命令已发出，提交结果不明，绝不当作"可安全重试"。
            *outcome = DbErrMeansNotCommitted(e) ? RefundDbOutcome::NotCommitted
                                                 : RefundDbOutcome::UnknownCommit;
            if (err) *err = L"退款失败";
            return false;
        }
        if (affected != 1)
        {
            *outcome = UiDbAffected::Classify(affected) == UiDbAffected::Kind::Zero
                ? RefundDbOutcome::NotCommitted : RefundDbOutcome::UnknownCommit; // >1 rows may have changed.
            if (err) *err = L"退款未生效（库里没有这个玩家的点数行）";
            Log::GetLog()->warn("[ZeroARKTrait] refund db affected={} (expected 1; zero=not-committed, multiple=UNKNOWN REVIEW) eos={} +{}",
                                affected, AsaApi::Tools::Utf8Encode(eos), cost);
            return false;
        }
        //  修复（R-10）：退款成功后失效该玩家的 db 点数缓存（面板别再拿旧余额）
        { std::lock_guard<std::mutex> lock(g_db_mu); g_db_points_cache.erase(eos); }
        std::string val;
        //  traitfix-chargesym2（残留③）：退款后回读余额改用【与扣费侧同一份】ParseBalanceInt。
        //   原来是 atoi："9999999999"/"12abc"/空串会被静默读成 0 或截断值，然后当真实余额
        //   写进回执/日志 ⇒ 退款本身成功，但报出去的余额可能是假的。现在解析不出就不写
        //   nowOut（调用方按"读不到"处理）+ warn 明确喊出来，绝不静默给个 0。
        if (c.QueryOne("SELECT " + vcol + " FROM " + tbl + " WHERE " + kcol + " = " + key, val, e))
        {
            int now = 0;
            if (ParseBalanceInt(val, &now)) { if (nowOut) *nowOut = now; }
            else Log::GetLog()->warn("[ZeroARKTrait] refund db bad balance value eos={} raw={} (退款已提交，仅余额读数异常)",
                                     AsaApi::Tools::Utf8Encode(eos), val);
        }
        *outcome = RefundDbOutcome::Ok;
        return true;
    }

    // 没有 ArkShop 的服 —— 插件自建库表（尽力而为，失败不影响运行）
    //   注意：库必须已存在才能连上（MySQL 协议里连库是握手的一部分），
    //   所以"建库"这步只能先连到不带库名的连接去执行。这里做三件事：
    //     ① 先按配置的库名连；连不上是 1049(unknown database) 就连到 information_schema
    //        再 CREATE DATABASE，然后再连一次目标库
    //     ② 连上目标库后 CREATE TABLE IF NOT EXISTS（列名与 ArkShop 一致）
    //     ③  流水表 arkshoplogtransactions 在同一连接上一并建出来 ——
    //        「动钱必须记流水」这条项目规矩依赖它，不能等第一次扣费写失败才补建（trait25fix F1）
    bool EnsureDbTableImpl(std::string& err)
    {
        if (g_db_host.empty()) { err = "db_host not configured"; return false; }
        const std::string host = Narrow(g_db_host);
        const std::string user = Narrow(g_db_user);
        const std::string pass = Narrow(g_db_pass);
        const std::string db   = Narrow(g_db_name);
        const std::string tbl  = Narrow(g_db_table);
        const std::string key  = Narrow(g_db_key);
        const std::string val  = Narrow(g_db_val);

        // 建表语句（与 ArkShop 的 arkshopplayers 一致的列风格：主键 EosId + 整型 Points）
        const std::string createSql =
            "CREATE TABLE IF NOT EXISTS `" + tbl + "` ("
            "`Id` INT NOT NULL AUTO_INCREMENT,"
            "`EosId` VARCHAR(50) NOT NULL,"
            "`Kits` LONGTEXT NOT NULL,"
            "`Points` INT DEFAULT 0,"
            "`TotalSpent` INT DEFAULT 0,"
            "PRIMARY KEY (`Id`),"
            "UNIQUE KEY `EosId_UNIQUE` (`EosId`)"
            ") ENGINE=InnoDB DEFAULT CHARSET=utf8";

        minimysql::Conn target;
        return DbAutoCreatePolicy::Bootstrap(err,
            [&](int& code,std::string& why) { target.Close(); return target.Open(host,g_db_port,user,pass,db,why,&code); },
            [&](std::string& why) {
                minimysql::Conn admin;
                if (!admin.Open(host,g_db_port,user,pass,"information_schema",why)) return false;
                return admin.Exec("CREATE DATABASE IF NOT EXISTS `" + db + "` DEFAULT CHARSET utf8mb4",why);
            },
            [&](std::string& why) {
                if (!target.Exec(createSql,why)) return false;
                if (g_ledger_enabled) LedgerEnsureTable(target);
                return true;
            });
    }

    bool EnsureDbTable(std::string& err)
    {
        return DbAutoCreatePolicy::Run(g_db_auto_create,err,[&] { return EnsureDbTableImpl(err); });
    }

    // 从数据库读某玩家的点数。成功返回 true
    //   readOnly=false 时允许自动建档（没这条记录就插一条 0 点）
    bool FetchPointsFromDb(const std::wstring& eosId, int& out, bool allowAutoInsert = true)
    {
        if (g_db_host.empty() || g_db_user.empty() || eosId.empty()) return false;

        // 先看缓存
        {
            std::lock_guard<std::mutex> lock(g_db_mu);
            std::map<std::wstring, std::pair<int, DWORD>>::const_iterator it = g_db_points_cache.find(eosId);
            if (it != g_db_points_cache.end())
            {
                const DWORD age = (GetTickCount() - it->second.second) / 1000;
                //  traitfix8h（1）：g_db_refresh_seconds 已在载入处保证 >= 0（负数回落默认 20），
                //   (DWORD) 强转自洽。0 的既有语义 = 有效期 0 秒 ⇒ 比较恒 false ⇒ 不用缓存、
                //   每次都直查数据库（这里只是写清口径，行为未动）。
                if (age < (DWORD)g_db_refresh_seconds) { out = it->second.first; return true; }
            }
        }

        minimysql::Conn conn;
        std::string err;
        // 线程修复（问题三）：退避期内不再真连 —— 上次失败后 30 秒内直接降级到 push 表
        if (!DbBackoffOpen()) return false;
        // 首次调用时确保库/表存在（auto_create=1 生效；失败不致命，继续试查）
        if (g_db_auto_create && !g_db_table_ready)
        {
            std::string e0;
            if (EnsureDbTable(e0)) g_db_table_ready = true;
            else Log::GetLog()->warn("[ZeroARKTrait] auto_create: {}", e0);
        }
        if (!conn.Open(Narrow(g_db_host), g_db_port, Narrow(g_db_user), Narrow(g_db_pass), Narrow(g_db_name), err))
        {
            DbBackoffMark();
            Log::GetLog()->warn("[ZeroARKTrait] db connect failed: {}", err);
            return false;
        }
        //  traitfix-chargesym（P2-1）：EOS 字面量改走 SqlLit（与退款/流水/扣费同一口径）
        const std::string sql = "SELECT `" + Narrow(g_db_val) + "` FROM `" + Narrow(g_db_table) + "` WHERE `"
                              + Narrow(g_db_key) + "`=" + SqlLit(eosId, 50) + " LIMIT 1";
        std::string val;
        if (!conn.QueryOne(sql, val, err))
        {
            // 查不到这条记录 ⇒ 自动建档（0 点）
            //   这是"自建数据库"的核心：让没装 ArkShop 的服也能立刻用起来
            if (err == "no rows" && DbAutoCreatePolicy::MayInsert(allowAutoInsert, g_db_auto_insert))
            {
                std::string e2;
                const std::string ins = "INSERT IGNORE INTO `" + Narrow(g_db_table) + "` (`" + Narrow(g_db_key)
                                      + "`, `" + Narrow(g_db_val) + "`) VALUES (" + SqlLit(eosId, 50) + ", 0)";
                if (conn.Exec(ins, e2))
                {
                    conn.Close();
                    out = 0;
                    { std::lock_guard<std::mutex> lock(g_db_mu); g_db_points_cache[eosId] = std::make_pair(0, GetTickCount()); }
                    Log::GetLog()->info("[ZeroARKTrait] db auto-created row (0 points) for {}", AsaApi::Tools::Utf8Encode(eosId));
                    return true;
                }
                Log::GetLog()->warn("[ZeroARKTrait] db auto-insert failed: {}", e2);
            }
            // 线程修复：查询层面的失败（网络/超时/服务器错误）也进退避，别每个周期都重试
            if (err != "no rows") DbBackoffMark();
            Log::GetLog()->warn("[ZeroARKTrait] db query failed: {} (sql={})", err, sql);
            return false;
        }
        conn.Close();
        try { out = std::stoi(val); }
        catch (...) { Log::GetLog()->warn("[ZeroARKTrait] db value not a number: [{}]", val); return false; }

        {
            std::lock_guard<std::mutex> lock(g_db_mu);
            g_db_points_cache[eosId] = std::make_pair(out, GetTickCount());
        }
        return true;
    }

    // 通用：按行读一个 UTF-8 的 ini，回调 (key, value)
    //  traitfix8b（4）：返回读取成败 —— 打不开文件、或读到一半流坏（f.bad()）都算失败；
    //   原来的调用方照旧忽略返回值（行为不变），点数表据此决定要不要用不完整的表覆盖内存
    bool LoadUtf8Kv(const std::wstring& fileName,
                    const std::function<void(const std::wstring&, const std::wstring&)>& cb)
    {
        //  2026-09-22 踩的坑：`std::ifstream(const char*)` 在 MSVC 上按本地代码页解析路径
        //   ⇒ 文件名里有中文（本文件的三个 ini 都带中文）就永远打不开(open=0)。
        //   原来 trait_names.ini 是纯 ASCII 名，所以这个坑一直没暴露。
        //   修法：直接用 MSVC 的 wchar_t* 重载 `ifstream(const wchar_t*)` ⇒ 原生支持 Unicode 路径。
        const std::string narrow = AsaApi::Tools::GetCurrentDir() + "/ArkApi/Plugins/ZeroARKTrait/" + AsaApi::Tools::Utf8Encode(fileName);
        const std::wstring wpath = AsaApi::Tools::Utf8Decode(narrow);
        std::ifstream f(wpath.c_str(), std::ios::binary);
        if (!f.is_open())
        {
            Log::GetLog()->warn("[ZeroARKTrait] cfg NOT found: {}", narrow);
            return false;
        }
        std::string raw;
        while (std::getline(f, raw))
        {
            if (raw.size() >= 3 && (unsigned char)raw[0] == 0xEF
                && (unsigned char)raw[1] == 0xBB && (unsigned char)raw[2] == 0xBF)
                raw = raw.substr(3);
            std::wstring t = Trim(AsaApi::Tools::Utf8Decode(raw));
            if (t.empty() || t[0] == L'#' || t[0] == L';') continue;
            const size_t eq = t.find(L'=');
            if (eq == std::wstring::npos) continue;
            cb(Trim(t.substr(0, eq)), Trim(t.substr(eq + 1)));
        }
        return !f.bad();   // 读到一半坏掉（磁盘/IO 故障）⇒ false，别把半截内容当"读到了"
    }

    // ── 价目表：词条名=基础价
    // ===== v1.15.8：给玩家看的消息 —— 全部可配置 + 中英双语 =====
    //   两份语言文件：ZeroARKTrait-messages-<lang>.ini（零注释 / UTF-8 无 BOM）
    //   -settings.ini 的 msg_lang 决定读哪一份（默认 zh）；想加别的语言，复制一份改名即可
    //   模板占位符 {0}~{3}；值里的 \n 会在发出前变成真换行；每条消息自带颜色标签 ⇒ 可单独改样式
    static std::map<std::wstring, std::wstring> g_msgs;
    static std::wstring g_msg_lang = L"zh";
    static int g_msg_missing = 0;

    std::wstring OptionalMsgRaw(const std::wstring& key) { auto it=g_msgs.find(key); return it==g_msgs.end()?L"":it->second; }

    void LoadMessages()
    {
        g_msgs.clear();
        g_msg_missing = 0;
        const std::wstring file = L"ZeroARKTrait-messages-" + g_msg_lang + L".ini";
        LoadUtf8Kv(file.c_str(), [](const std::wstring& k, const std::wstring& v) {
            if (!k.empty()) g_msgs[k] = v;
        });
        Log::GetLog()->info("[ZeroARKTrait] messages: lang={} entries={}",
                            AsaApi::Tools::Utf8Encode(g_msg_lang), g_msgs.size());
        if (g_msgs.empty())
            Log::GetLog()->warn("[ZeroARKTrait] message file not found or empty: {}",
                                AsaApi::Tools::Utf8Encode(file));
    }

    std::wstring Msg(const std::wstring& key,
                     const std::wstring& a0 = L"", const std::wstring& a1 = L"",
                     const std::wstring& a2 = L"", const std::wstring& a3 = L"")
    {
        std::map<std::wstring, std::wstring>::iterator it = g_msgs.find(key);
        if (it == g_msgs.end())
        {
            if (g_msg_missing < 20)
            {
                ++g_msg_missing;
                Log::GetLog()->warn("[ZeroARKTrait] msg key missing: {}", AsaApi::Tools::Utf8Encode(key));
            }
            return L"[msg:" + key + L"]";
        }
        std::wstring t = it->second;
        const std::wstring* args[4] = { &a0, &a1, &a2, &a3 };
        for (int i = 0; i < 4; ++i)
        {
            const std::wstring ph = L"{" + std::to_wstring(i) + L"}";
            size_t p;
            while ((p = t.find(ph)) != std::wstring::npos) t.replace(p, ph.size(), *args[i]);
        }
        std::wstring out;
        for (size_t i = 0; i < t.size(); ++i)
        {
            if (t[i] == L'\\' && i + 1 < t.size() && t[i + 1] == L'n') { out += L'\n'; ++i; }
            else out += t[i];
        }
        return out;
    }

    // 取消息原文—— 不做 `{0}~{3}` 替换
    //   为什么需要：`Msg()` 会把模板里的 `{0}` 换成传入的（默认空）参数
    //   ⇒ 面板拿到的是 `分`（占位符被吃掉）⇒ 数字永远出不来（2026-09-28 真机破案）
    //   ⇒ `Fmt_*` 这类"格式模板"必须原样下发，让面板自己填数据
    std::wstring MsgRaw(const std::wstring& key)
    {
        std::map<std::wstring, std::wstring>::iterator it = g_msgs.find(key);
        if (it == g_msgs.end()) return Msg(key);   // 缺失时沿用 `[msg:key]` + 告警
        return it->second;
    }

    void LoadShopPriceTable()
    {
        g_shop_price_table.clear();
        LoadUtf8Kv(L"ZeroARKTrait-prices.ini", [](const std::wstring& k, const std::wstring& v) {
            if (k.empty() || v.empty())
            {
                Log::GetLog()->error("[ZeroARKTrait] price REJECTED (empty key or value): {}={}",
                                     AsaApi::Tools::Utf8Encode(k), AsaApi::Tools::Utf8Encode(v));
                return;
            }
            //  第三轮（R-09 残余 + 严格解析）：基础价必须是【整串可解析的有限正数】——
            //   0 / 负数 / 非有限值 / "1abc" 这类"数字前缀+垃圾"一律记 error 并跳过该行。
            //   原来只要求 value 非空就 _wtof，0 价也能进表 ⇒ 最终 0 价 = 免费发货（真钱 bug）。
            //   （现役三份价格表全是 50~2000 的正数，收紧不会误伤任何一条）
            double base = 0.0;
            if (!StrictFloat(v, base) || !std::isfinite(base) || base <= 0.0)
            {
                Log::GetLog()->error("[ZeroARKTrait] price REJECTED (must be a fully-parseable finite positive number): {}={}",
                                     AsaApi::Tools::Utf8Encode(k), AsaApi::Tools::Utf8Encode(v));
                return;   // 该行不入表 ⇒ 该词条按"没定价"拒绝
            }
            //  traitfix8h（2）：安全上界 1e9 —— 算价路径要把基础价参与浮点乘法后再转 int，
            //   无上界的价配上系数可能超出 int 可表示范围（浮点转 int 超界 = 未定义行为）。
            //   超界的那一条不载入并写 Warn（写明键名与值），绝不静默接受。
            if (base > 1000000000.0)
            {
                Log::GetLog()->warn("[ZeroARKTrait] price REJECTED (exceeds upper bound 1000000000): {}={}",
                                    AsaApi::Tools::Utf8Encode(k), AsaApi::Tools::Utf8Encode(v));
                return;   // 该行不入表 ⇒ 该词条按"没定价"拒绝
            }
            g_shop_price_table.push_back(std::make_pair(k, base));
        });
        Log::GetLog()->info("[ZeroARKTrait] price table: {} entries", g_shop_price_table.size());
    }

    static std::wstring g_shop_trait_lang = L"zh";     // 给玩家看的词条名用中文还是英文（zh|en）
    std::wstring LangNameOf(const std::wstring& in);   //  v1.16.1（实现见下方，先声明）

    // 用插件自己读到的价目表拼出下发给客户端面板的正文。
    //   目的：没人从外部推价目时，面板照样能显示全部条目（用户要求"让插件自己读"）；
    //   外部经 RCON 推来的 g_shop_price_text 仍作为可选覆盖优先使用。
    std::wstring BuildShopDataFromOwnTable()
    {
        std::wstring s = L"POINTS|0";
        for (size_t i = 0; i < g_shop_price_table.size(); ++i)
        {
            wchar_t buf[96];
            // 按 trait_lang 决定推中文名还是英文名（玩家只看一种）
            swprintf_s(buf, L"|%s|%g", LangNameOf(g_shop_price_table[i].first).c_str(), g_shop_price_table[i].second);
            s += buf;
        }
        return s;
    }

    // 把内部名/中文名/别名统一成"当前显示语言"的名字（只给玩家看）
    //   协议 / 审计 / 数据库 永远用内部英文名 （红线不动）
    std::wstring LangNameOf(const std::wstring& in)
    {
        const bool wantEn = (g_shop_trait_lang == L"en");
        for (size_t i = 0; i < _countof(kTraitNames); ++i)
        {
            if (_wcsicmp(in.c_str(), kTraitNames[i].cn) == 0 ||
                _wcsicmp(in.c_str(), kTraitNames[i].en) == 0)
                return wantEn ? std::wstring(kTraitNames[i].en) : std::wstring(kTraitNames[i].cn);
        }
        return in;     // 认不出的原样返回（别吞掉）
    }

    // ===== v1.15.7：权限组折扣 + 官方 Permissions 插件（动态接入）=====
    //   折扣表：权限组名 -> 折扣百分比（10 = 打九折），来自 ZeroARKTrait-discounts.ini（零注释）
    static std::vector<std::pair<std::wstring, float>> g_shop_discount_table;
    static std::wstring g_shop_discount_mode = L"highest";   // highest（取最大 默认）| stack（叠加）
    static bool g_perm_has_perm_enabled = true;              // 是否用 Permissions 判权限（false=回退本地闸门）
    static std::wstring g_shop_perm_admin = L"ZeroARKTrait.admin";   // 管理权限串（Permissions 里配）

    void LoadDiscountTable()
    {
        g_shop_discount_table.clear();
        LoadUtf8Kv(L"ZeroARKTrait-discounts.ini", [](const std::wstring& k, const std::wstring& v) {
            //  第三轮复查补：折扣值也走严格整串 —— 原来 _wtof 会把 "5%off" 收成 5，
            //   折扣直接进单价算式 ⇒ 解析不严等于给错折扣。非法值忽略并记 warn。
            if (!k.empty() && !v.empty())
            {
                double dv = 0.0;
                if (StrictFloat(v, dv) && std::isfinite(dv))
                    g_shop_discount_table.push_back(std::make_pair(k, (float)dv));
                else
                    Log::GetLog()->warn("[ZeroARKTrait] discounts: {} 的值不是完整数值，已忽略", AsaApi::Tools::Utf8Encode(k));
            }
        });
        Log::GetLog()->info("[ZeroARKTrait] discount table: {} entries, mode={}",
                            g_shop_discount_table.size(), AsaApi::Tools::Utf8Encode(g_shop_discount_mode));
    }

    // ---- 官方 Permissions：动态加载（没装也不影响启动，照本机其它插件的做法）----
    //   导出名是从 Permissions.dll 的 dumpbin /exports 原文抄下来的（没有头文件，所以按符号来）
    typedef bool (*FnPermIsPlayerHasPermission)(const FString&, const FString&);
    typedef TArray<FString>* (*FnPermGetPlayerGroups)(TArray<FString>*, const FString&);
    static HMODULE g_perm_dll = nullptr;
    static FnPermIsPlayerHasPermission g_perm_has = nullptr;
    static FnPermGetPlayerGroups      g_perm_groups = nullptr;
    static bool g_perm_tried = false;

    void LoadPermissionsApi()
    {
        if (g_perm_tried) return;
        g_perm_tried = true;
        // GetCurrentDir() 返回的是窄字符串(AsaApi 老规矩) ⇒ 用窄串拼路径 + LoadLibraryA
        const std::string dir = AsaApi::Tools::GetCurrentDir();
        const std::string path = dir + "\\ArkApi\\Plugins\\Permissions\\Permissions.dll";
        g_perm_dll = ::LoadLibraryA(path.c_str());
        if (g_perm_dll == nullptr)
        {
            Log::GetLog()->warn("[ZeroARKTrait] Permissions plugin NOT found ({}) -> 权限判断回退到本地闸门", path);
            return;
        }
        g_perm_has = (FnPermIsPlayerHasPermission)::GetProcAddress(g_perm_dll,
            "?IsPlayerHasPermission@Permissions@@YA_NAEBVFString@@0@Z");
        g_perm_groups = (FnPermGetPlayerGroups)::GetProcAddress(g_perm_dll,
            "?GetPlayerGroups@Permissions@@YA?AV?$TArray@VFString@@V?$TSizedDefaultAllocator@$0CA@@@@@AEBVFString@@@Z");
        Log::GetLog()->info("[ZeroARKTrait] Permissions plugin loaded: IsPlayerHasPermission={} GetPlayerGroups={}",
                            (g_perm_has != nullptr), (g_perm_groups != nullptr));
    }

    bool PermHas(const std::wstring& eos, const std::wstring& perm)
    {
        if (g_perm_has == nullptr || eos.empty() || perm.empty()) return false;
        FString a(eos.c_str()), b(perm.c_str());
        return g_perm_has(a, b);
    }

    std::vector<std::wstring> PermGroups(const std::wstring& eos)
    {
        std::vector<std::wstring> out;
        if (g_perm_groups == nullptr || eos.empty()) return out;
        TArray<FString> arr;
        FString a(eos.c_str());
        g_perm_groups(&arr, a);
        for (int i = 0; i < arr.Num(); ++i) out.push_back(std::wstring(*arr[i]));
        return out;
    }

    // 算这个玩家在这些权限组下的折扣百分比（highest=取最大 / stack=叠加；上限 95% 防 0 元）
    float DiscountFor(const std::vector<std::wstring>& groups)
    {
        float best = 0.0f, sum = 0.0f;
        for (size_t i = 0; i < groups.size(); ++i)
        {
            for (size_t j = 0; j < g_shop_discount_table.size(); ++j)
            {
                if (_wcsicmp(groups[i].c_str(), g_shop_discount_table[j].first.c_str()) == 0)
                {
                    const float d = g_shop_discount_table[j].second;
                    if (d > best) best = d;
                    sum += d;
                }
            }
        }
        float use = (g_shop_discount_mode == L"stack") ? sum : best;
        if (use < 0.0f) use = 0.0f;
        if (use > 95.0f) use = 95.0f;
        return use;
    }

    // 权限组查询带 30 秒缓存（别每 2 秒对每个玩家都去问一次 Permissions）
    //   线程修复（问题一）：这张缓存会被命令回调线程（算价/买）与 Tick 线程同时读写 ⇒ 必须加锁
    //   （PermGroups 本体要调 Permissions 插件的函数指针，不能拿着锁去调 ⇒ 只锁缓存本身）
    static std::map<std::wstring, std::pair<std::vector<std::wstring>, unsigned long long>> g_perm_group_cache;
    static std::mutex g_perm_cache_mu;
    std::vector<std::wstring> PermGroupsCached(const std::wstring& eos)
    {
        if (eos.empty()) return std::vector<std::wstring>();
        const unsigned long long now = GetTickCount64();
        {
            std::lock_guard<std::mutex> lk(g_perm_cache_mu);
            std::map<std::wstring, std::pair<std::vector<std::wstring>, unsigned long long>>::iterator it = g_perm_group_cache.find(eos);
            if (it != g_perm_group_cache.end() && now - it->second.second < 30000ULL) return it->second.first;
        }
        std::vector<std::wstring> g = PermGroups(eos);
        std::lock_guard<std::mutex> lk(g_perm_cache_mu);
        g_perm_group_cache[eos] = std::make_pair(g, now);
        return g;
    }

    // ── 恐龙价值表：物种=系数
    //  修复（R-09/R-12）+ 本轮再修：
    //    硬校验只保留"必须是有限正数"：0/负数/NaN/±inf ⇒ 拒绝该条并记 error。
    //      0 或负数会算出 0 价 ⇒ 免费发货，这才是真钱 bug；**这个行为不许回退**。
    //      （上一轮写的 0.15~2.0 死区间会误杀现役档位：现役配置有 60 条 0.1125、
    //        交付配置有 44 条 3.0 ⇒ 那些物种变成不能买 = 商店静默少一批货，已放宽）
    //    可选区间 species_coef_min / species_coef_max（settings.ini，未写或写 0 = 该侧不启用）：
    //      用户显式设了才卡区间，越界条目记 error（带键名、值、生效区间）并按"没有系数"处理。
    //    `default` 行照样解析并存值，但生不生效看 use_species_default 开关（默认 0 = 不生效，
    //      未列物种一律拒买 —— 主人 2026-10-01 口径；三处判断同源：这里 / SpeciesCoefOf / SpeciesCoefHit）。
    void LoadShopSpeciesI18nTable()
    {
        g_species_i18n.clear();
        const std::string narrow = AsaApi::Tools::GetCurrentDir() + "/ArkApi/Plugins/ZeroARKTrait/ZeroARKTrait-species-i18n.ini";
        const std::wstring wpath = AsaApi::Tools::Utf8Decode(narrow);
        std::ifstream f(wpath.c_str(), std::ios::binary);
        if (!f.is_open())
        {
            Log::GetLog()->warn("[ZeroARKTrait] species i18n NOT found: {}", narrow);
            return;
        }
        std::wstring curKey;
        SpeciesI18nEntry cur;
        std::string raw;
        while (std::getline(f, raw))
        {
            if (raw.size() >= 3 && (unsigned char)raw[0] == 0xEF
                && (unsigned char)raw[1] == 0xBB && (unsigned char)raw[2] == 0xBF)
                raw = raw.substr(3);
            std::wstring t = Trim(AsaApi::Tools::Utf8Decode(raw));
            if (t.empty() || t[0] == L'#' || t[0] == L';') continue;
            if (t.front() == L'[' && t.back() == L']' && t.size() > 2)
            {
                if (!curKey.empty()) g_species_i18n[curKey] = cur;
                curKey = ToLowerAscii(Trim(t.substr(1, t.size() - 2)));
                cur = SpeciesI18nEntry();
                continue;
            }
            if (curKey.empty()) continue;
            const size_t eq = t.find(L'=');
            if (eq == std::wstring::npos) continue;
            const std::wstring k = ToLowerAscii(Trim(t.substr(0, eq)));
            const std::wstring v = Trim(t.substr(eq + 1));
            if (k == L"en") cur.en = v;
            else if (k == L"zh") cur.zh = v;
            else if (k == L"variant_en") cur.variant_en = v;
            else if (k == L"variant_zh") cur.variant_zh = v;
        }
        if (!curKey.empty()) g_species_i18n[curKey] = cur;
        Log::GetLog()->info("[ZeroARKTrait] species i18n table: {} entries", g_species_i18n.size());
    }

    std::wstring SpeciesDisplayByBp(const std::wstring& bp)
    {
        if (bp.empty()) return L"";
        const auto it = g_species_i18n.find(ToLowerAscii(Trim(bp)));
        if (it == g_species_i18n.end()) return L"";
        const SpeciesI18nEntry& e = it->second;
        const bool useEn = (_wcsicmp(g_msg_lang.c_str(), L"en") == 0);
        if (useEn)
        {
            if (!e.variant_en.empty()) return e.variant_en;
            if (!e.en.empty()) return e.en;
            if (!e.variant_zh.empty()) return e.variant_zh;
            return e.zh;
        }
        if (!e.variant_zh.empty()) return e.variant_zh;
        if (!e.zh.empty()) return e.zh;
        if (!e.variant_en.empty()) return e.variant_en;
        return e.en;
    }

    void LoadShopSpeciesTable()
    {
        g_shop_species_table.clear();
        g_shop_species_map.clear();
        g_shop_species_default = -1.0;
        LoadUtf8Kv(L"ZeroARKTrait-species-bp.ini", [](const std::wstring& k, const std::wstring& v) {
            if (k.empty() || v.empty()) return;
            //  第三轮（严格解析）：整串必须能完全解析成数字（允许首尾空白）——
            //   "1abc" 这类"数字前缀+垃圾"不再被 _wtof 当成 1 收下；失败按"没有系数"处理
            double coef = 0.0;
            if (!StrictFloat(v, coef))
            {
                Log::GetLog()->error("[ZeroARKTrait] species coef REJECTED (not a fully-parseable number): {}={}",
                                     AsaApi::Tools::Utf8Encode(k), AsaApi::Tools::Utf8Encode(v));
                return;
            }
            // NaN 与任何比较都是 false、±inf 过不了 isfinite ⇒ 这两个判断全兜住
            if (!std::isfinite(coef) || !(coef > 0.0))
            {
                Log::GetLog()->error("[ZeroARKTrait] species coef REJECTED (must be a finite positive number): {}={}",
                                     AsaApi::Tools::Utf8Encode(k), AsaApi::Tools::Utf8Encode(v));
                return;   // 该条按"没有系数"处理
            }
            // 可选区间（未启用时 min/max 都是 0，不拦任何正系数）
            if ((g_species_coef_min > 0.0 && coef < g_species_coef_min) ||
                (g_species_coef_max > 0.0 && coef > g_species_coef_max))
            {
                Log::GetLog()->error("[ZeroARKTrait] species coef REJECTED (out of range {:g}~{:g}): {}={}",
                                     g_species_coef_min, g_species_coef_max,
                                     AsaApi::Tools::Utf8Encode(k), AsaApi::Tools::Utf8Encode(v));
                return;   // 该条按"没有系数"处理
            }
            //  traitfix8h（2）：安全上界 1000.0 —— 系数直接乘进实付价，无上界的系数
            //   会把算价结果顶出 int 可表示范围（浮点转 int 超界 = 未定义行为）。
            //   超界的那一条不载入并写 Warn（写明键名与值），绝不静默接受。
            if (coef > 1000.0)
            {
                Log::GetLog()->warn("[ZeroARKTrait] species coef REJECTED (exceeds upper bound 1000): {}={}",
                                    AsaApi::Tools::Utf8Encode(k), AsaApi::Tools::Utf8Encode(v));
                return;   // 该条按"没有系数"处理
            }
            if (_wcsicmp(k.c_str(), L"default") == 0) g_shop_species_default = coef;
            else
            {
                g_shop_species_table.push_back(std::make_pair(k, coef));
                g_shop_species_map[ToLowerAscii(k)] = coef;
            }
        });
        LoadShopSpeciesI18nTable();
        // 启动日志把当前口径说清楚（开关在 LoadShopSettings 里已先载入 —— 载入顺序见 LoadShopConfig）
        if (g_species_use_default)
        {
            if (g_shop_species_default >= 0.0)
                Log::GetLog()->info("[ZeroARKTrait] species table: {} entries, default fallback={} (use_species_default=1: unlisted species buy at default)",
                                    g_shop_species_table.size(), g_shop_species_default);
            else
                Log::GetLog()->warn("[ZeroARKTrait] species table: {} entries, use_species_default=1 but NO default line: unlisted species will still be REFUSED",
                                    g_shop_species_table.size());
        }
        else
        {
            if (g_shop_species_default >= 0.0)
                Log::GetLog()->warn("[ZeroARKTrait] 检测到 default={}，当前按『未列物种一律拒买』处理（与主人 2026-10-01 口径一致）；要让它兜底，把 ZeroARKTrait-settings.ini 的 use_species_default 设成 1。",
                                    g_shop_species_default);
            else
                Log::GetLog()->warn("[ZeroARKTrait] species table: {} entries, NO default line: unlisted species will be REFUSED",
                                    g_shop_species_table.size());
        }
    }

    // ── 商店设置：等级系数 + 点数来源
    // 自给自足的点数（实现写在下方，这里先声明 ⇒ 配置加载 / 启动处就能用）
    static std::wstring g_charge_mode = L"unsupported";        // plugin=插件自己扣 | bot=机器人扣（老方式）| none
    // 功能总开关（用户要求「功能可以开关，不能修改」 默认都保持原有行为）
    static bool g_ui_purchase_enabled = false; // UI purchases require explicit opt-in.
    //  面板购买是正式功能：不再由测试编译开关门控，改由配置 ui_purchase_enabled 控制（主人 2026-11-13："面板保留购买"）
    constexpr bool kUiPurchaseTransactionReady = true;
    static bool g_ui_enabled = true;                   // 0 = 不自动挂面板 buff（只留聊天菜单）
    static bool g_order_enabled = true;                // 0 = 拒绝 Trait 订单（只留查询/加删）
    // （g_shop_trait_lang 的声明已提到上方）
    void LoadFilePoints(bool quiet = false);
    int  FilePointsOf(const std::wstring& eos);
    bool FilePointsReadFailed();   // traitfix8b（4）：最近一次重读点数文件是否失败（回执如实报告用）
    bool FilePointsAdd(const std::wstring& eos, int delta, int* nowValue,
                       bool* readFailedOut = nullptr);   // traitfix8c（1）：读失败如实上报
    // 发货失败 ⇒ 把刚扣的点退回去（定义在 FilePointsAdd 之后）
    bool RefundJobIfCharged(const Job& j, const std::wstring& reason);
    bool FilePointsErase(const std::wstring& eos, bool* saveFailedOut = nullptr,
                         bool* readFailedOut = nullptr);   // traitfix8c（1）：读失败如实上报
    int  ComputePrice(const std::wstring& traitCn, int tier, const std::wstring& species, const std::wstring& eos);
    int  ComputePriceWith(const std::wstring& traitCn, int tier, const std::wstring& species,
                          const std::vector<std::wstring>& groups);
    //  traitfix-chargesym（P0-1）：结局出参 —— 扣费侧与退款侧【同一判定、同一枚举】
    //   （DbErrMeansNotCommitted / RefundDbOutcome，见 :1744 起）。
    //  traitfix-chargesym2（残留①）：去掉 =nullptr 默认值 ⇒ 漏传直接编译不过；函数内部
    //   初值取 UnknownCommit（保守），确定未提交的出口才显式降级为 NotCommitted。
    bool ChargePoints(const std::wstring& eos, int cost, std::wstring* err,
                      RefundDbOutcome* outcome);

    void LoadShopSettings()
    {
        LoadUtf8Kv(L"ZeroARKTrait-settings.ini", [](const std::wstring& k, const std::wstring& v) {
            //  第三轮复查补：等级系数也走严格整串 —— 原来 _wtof 会把 "1abc" 收成 1，
            //   而等级系数是直接乘进实付价的 ⇒ 解析不严等于价格算错。非法值一律忽略并记 warn。
            if (k == L"tier1" || k == L"tier2" || k == L"tier3")
            {
                const int ti = (k == L"tier1") ? 0 : ((k == L"tier2") ? 1 : 2);
                double tv = 0.0;
                //  traitfix8h（2）：安全上界 1000.0 —— 等级系数直接乘进实付价，无上界的系数
                //   会把算价结果顶出 int 可表示范围（浮点转 int 超界 = 未定义行为）。
                //   超界的那一条不载入（保持原值）并写 Warn（写明键名与值），绝不静默接受。
                if (StrictFloat(v, tv) && std::isfinite(tv) && tv <= 1000.0)
                    g_shop_tier_coef[ti] = (float)tv;
                else if (StrictFloat(v, tv) && std::isfinite(tv))
                    Log::GetLog()->warn("[ZeroARKTrait] settings: {} 的值 {} 超过上界 1000，已忽略（保持原值 {}）",
                                        AsaApi::Tools::Utf8Encode(k), tv, g_shop_tier_coef[ti]);
                else
                    Log::GetLog()->warn("[ZeroARKTrait] settings: {} 的值不是完整数值，已忽略（保持原值 {}）",
                                        AsaApi::Tools::Utf8Encode(k), g_shop_tier_coef[ti]);
            }
            else if (k == L"points_mode")      g_shop_points_mode = v;
            else if (k == L"points_cmd")       g_shop_points_cmd = v;
            else if (k == L"points_cmd_seconds") g_shop_points_cmd_seconds = _wtoi(v.c_str());
            else if (k == L"push_seconds")     g_shop_push_seconds = _wtoi(v.c_str());
            // 面板开合键可配置（默认 F2）—— 建议填 UE 的按键名，如 F2 / F3 / F4
else if (k == L"ui_key") {
                if (BuffIconProtocol::UpdateKey(v, g_shop_ui_key, g_shop_ui_key_emit) == BuffIconProtocol::KeyResult::Invalid) {
                    Log::GetLog()->warn("[ZeroARKTrait] invalid ui_key={}, retaining previous key {} and emit state {}", AsaApi::Tools::Utf8Encode(v), AsaApi::Tools::Utf8Encode(g_shop_ui_key), g_shop_ui_key_emit);
                }
            }
            else if (k == L"ui_buff_icon") {
                if (v == L"1" || v == L"0") g_shop_ui_buff_icon = (v == L"1");
                else { g_shop_ui_buff_icon = true; Log::GetLog()->warn("[ZeroARKTrait] invalid ui_buff_icon={}, using 1", AsaApi::Tools::Utf8Encode(v)); }
            }
            else if (k == L"join_tip")         g_shop_join_tip = !(v == L"0" || v == L"false");
            else if (k == L"join_tip_delay")   g_shop_join_tip_delay = _wtoi(v.c_str());
            // 权限组折扣 + 官方 Permissions 插件
            else if (k == L"discount_mode")    g_shop_discount_mode = v;                 // highest | stack
            else if (k == L"perm_admin")       g_shop_perm_admin = v;                    // 管理权限串
            else if (k == L"perm_use")         g_perm_has_perm_enabled = !(v == L"0" || v == L"false" || v == L"no");
            // 给玩家看的消息用哪份语言文件（zh / en / 你自己加的语言码）
            else if (k == L"msg_lang")         g_msg_lang = v;
            // 谁负责扣点（plugin=插件自己扣 / bot=机器人扣（老方式）/ none=不扣）
            else if (k == L"charge_mode") { g_charge_mode = v; if (v != L"plugin") Log::GetLog()->warn("[ZeroARKTrait] unsupported charge_mode; purchases disabled (supported: plugin)"); }
            // 给玩家看的词条名语言（zh 中文 / en English）—— 只影响显示
            else if (k == L"trait_lang")       g_shop_trait_lang = v;
            // 功能总开关（0 / false / no = 关）
            else if (k == L"ui_purchase_enabled") g_ui_purchase_enabled = (v == L"1");
            else if (k == L"ui_enabled")       g_ui_enabled = !(v == L"0" || v == L"false" || v == L"no");
            else if (k == L"order_enabled")    g_order_enabled = !(v == L"0" || v == L"false" || v == L"no");
            // 点数数据库（points_mode=db 用）
            else if (k == L"db_host")          g_db_host = v;
            else if (k == L"db_port")          g_db_port = _wtoi(v.c_str());
            else if (k == L"db_user")          g_db_user = v;
            else if (k == L"db_pass")          g_db_pass = v;
            else if (k == L"db_name")          g_db_name = v;
            else if (k == L"db_table")         g_db_table = v;
            else if (k == L"db_key")           g_db_key = v;
            else if (k == L"db_val")           g_db_val = v;
            else if (k == L"db_refresh_seconds")
            {
                //  traitfix8h（1）：负数不许收 —— g_db_refresh_seconds 在缓存比较处被
                //   (DWORD) 强转（见 FetchPointsFromDb），-1 会变成 4294967295 秒 ⇒
                //   缓存"几乎永不过期"，玩家充点/扣点后长期看到旧数。
                //   收到负数 ⇒ 用默认值 20 并写 Warn（写明收到什么、最终用什么）。
                //   0 的语义保持不变：0 = 缓存有效期 0 秒 ⇒ 每次都直查数据库（不缓存）。
                const int n = _wtoi(v.c_str());
                if (n < 0)
                {
                    Log::GetLog()->warn("[ZeroARKTrait] settings: db_refresh_seconds 收到负数 [{}]（不合法），已改用默认值 20",
                                        AsaApi::Tools::Utf8Encode(v));
                    g_db_refresh_seconds = 20;
                }
                else
                    g_db_refresh_seconds = n;
            }
            // 没有 ArkShop 的服也能用 —— 允许插件自建库表并自动建档
            else if (k == L"auto_create")      g_db_auto_create = !(v == L"0" || v == L"false" || v == L"no");
            else if (k == L"auto_insert")      g_db_auto_insert = !(v == L"0" || v == L"false" || v == L"no");
            // v1.24.0：点数流水（每笔扣费/退费写库 + 只读命令 `Trait 流水/liushui/ledger`）
            else if (k == L"ledger_enabled")   g_ledger_enabled = !(v == L"0" || v == L"false" || v == L"no");
            else if (k == L"ledger_table")     g_ledger_table = v;
            else if (k == L"server_tag")       g_server_tag = v;     // 流水里的服名（空=按目录推导）
            //  trait25fix F2：RCON 回执的交法（auto=按本机码页实测 / plain / bytes / full）
            else if (k == L"rcon_wire")
            {
                if      (v == L"plain") g_rcon_wire_cfg = RCON_WIRE_PLAIN;
                else if (v == L"bytes") g_rcon_wire_cfg = RCON_WIRE_UTF8_BYTES;
                else if (v == L"full")  g_rcon_wire_cfg = RCON_WIRE_FULLWIDTH;
                else                    g_rcon_wire_cfg = -1;   // auto / 认不出的值都回到实测
            }
            // species.ini 的 default 兜底开关（0=未列物种一律拒买（默认）/ 1=按 default 兜底）
            //  第三轮（严格解析）：整串必须是完整整数 —— "1abc" 不再被 _wtoi 当成 1；
            //   解析失败按 0（拒买口径）处理，日志带上原字符串
            else if (k == L"use_species_default")
            {
                int n = 0;
                if (!StrictInt(v, n))
                    Log::GetLog()->warn("[ZeroARKTrait] use_species_default=[{}] is not a whole number -> treated as 0: unlisted species will be REFUSED",
                                        AsaApi::Tools::Utf8Encode(v));
                else
                    g_species_use_default = n;
            }
            // 物种系数可选区间（未写或写 0 = 该侧不启用；默认只拒非正数/非有限值）
            //  第三轮（严格解析）：整串必须能完全解析成数字 —— "0.15x" 这类按"该侧未启用"处理
            else if (k == L"species_coef_min")
            {
                if (!StrictFloat(v, g_species_coef_min))
                {
                    Log::GetLog()->warn("[ZeroARKTrait] species_coef_min=[{}] is not a number -> side disabled",
                                        AsaApi::Tools::Utf8Encode(v));
                    g_species_coef_min = 0.0;
                }
            }
            else if (k == L"species_coef_max")
            {
                if (!StrictFloat(v, g_species_coef_max))
                {
                    Log::GetLog()->warn("[ZeroARKTrait] species_coef_max=[{}] is not a number -> side disabled",
                                        AsaApi::Tools::Utf8Encode(v));
                    g_species_coef_max = 0.0;
                }
            }
            //  prices3sw（2026-10-07）：`||PRICES3|` / `||TIERS|` 两段是否照旧拼进推给面板的载荷。
            //   资产扫描确认这两段在客户端 mod 里零消费者 ⇒ 默认 0（不拼）。
            //   严格整串：不是完整整数（如 "1abc"）的按 0 处理并写 Warn（口径同 use_species_default）。
            else if (k == L"emit_prices3")
            {
                int n = 0;
                if (!StrictInt(v, n))
                    Log::GetLog()->warn("[ZeroARKTrait] emit_prices3=[{}] is not a whole number -> treated as 0 (segment not emitted)",
                                        AsaApi::Tools::Utf8Encode(v));
                else
                    g_emit_prices3 = n;
            }
            else if (k == L"emit_tiers")
            {
                int n = 0;
                if (!StrictInt(v, n))
                    Log::GetLog()->warn("[ZeroARKTrait] emit_tiers=[{}] is not a whole number -> treated as 0 (segment not emitted)",
                                        AsaApi::Tools::Utf8Encode(v));
                else
                    g_emit_tiers = n;
            }
        });
        if (g_shop_tier_coef[0] <= 0.0) g_shop_tier_coef[0] = 1.0;
        if (g_shop_tier_coef[1] <= 0.0) g_shop_tier_coef[1] = 1.5;
        if (g_shop_tier_coef[2] <= 0.0) g_shop_tier_coef[2] = 2.0;
        if (g_shop_points_cmd_seconds < 5) g_shop_points_cmd_seconds = 5;
        if (g_shop_push_seconds < 1) g_shop_push_seconds = 1;
        if (g_shop_join_tip_delay < 0)   g_shop_join_tip_delay = 0;
        if (g_shop_join_tip_delay > 120) g_shop_join_tip_delay = 120;
        // use_species_default 非法值（不是 0/1）按 0 处理并记 warn（_wtoi 解析不出的垃圾本来就落 0）
        if (g_species_use_default != 0 && g_species_use_default != 1)
        {
            Log::GetLog()->warn("[ZeroARKTrait] use_species_default={} is invalid (only 0/1) -> treated as 0: unlisted species will be REFUSED",
                                g_species_use_default);
            g_species_use_default = 0;
        }
        //  emit_prices3 / emit_tiers 非法值（不是 0/1）按 0 处理并记 warn（口径同 use_species_default）
        if (g_emit_prices3 != 0 && g_emit_prices3 != 1)
        {
            Log::GetLog()->warn("[ZeroARKTrait] emit_prices3={} is invalid (only 0/1) -> treated as 0 (segment not emitted)",
                                g_emit_prices3);
            g_emit_prices3 = 0;
        }
        if (g_emit_tiers != 0 && g_emit_tiers != 1)
        {
            Log::GetLog()->warn("[ZeroARKTrait] emit_tiers={} is invalid (only 0/1) -> treated as 0 (segment not emitted)",
                                g_emit_tiers);
            g_emit_tiers = 0;
        }
        // 系数区间：负数/非有限值一律视为"该侧不启用"（0），并记 warn
        if (!std::isfinite(g_species_coef_min) || g_species_coef_min < 0.0)
        {
            Log::GetLog()->warn("[ZeroARKTrait] species_coef_min is negative/invalid -> treated as unset (side disabled)");
            g_species_coef_min = 0.0;
        }
        if (!std::isfinite(g_species_coef_max) || g_species_coef_max < 0.0)
        {
            Log::GetLog()->warn("[ZeroARKTrait] species_coef_max is negative/invalid -> treated as unset (side disabled)");
            g_species_coef_max = 0.0;
        }
        // 启动日志：系数规则的完整口径（species.ini 在本函数之后载入，校验用的就是这两个值）
        if (g_species_coef_min > 0.0 || g_species_coef_max > 0.0)
            Log::GetLog()->info("[ZeroARKTrait] 系数规则：必须落在 {:g} ~ {:g}（species_coef_min/max，越界条目按没有系数处理）",
                                (g_species_coef_min > 0.0) ? g_species_coef_min : 0.0,
                                (g_species_coef_max > 0.0) ? g_species_coef_max : 0.0);
        else
            Log::GetLog()->info("[ZeroARKTrait] 系数规则：只拒绝非正数 / 非有限值（species_coef_min/max 未启用，任何正系数照收）");
        Log::GetLog()->info("[ZeroARKTrait] shop settings: tier={}/{}/{} points_mode={} cmd_sec={} push_sec={} ui_key={}",
                            g_shop_tier_coef[0], g_shop_tier_coef[1], g_shop_tier_coef[2],
                            AsaApi::Tools::Utf8Encode(g_shop_points_mode), g_shop_points_cmd_seconds,
                            g_shop_push_seconds, AsaApi::Tools::Utf8Encode(g_shop_ui_key));
        Log::GetLog()->info("[ZeroARKTrait] ledger: enabled={} table={} server_tag={}",
                            g_ledger_enabled, AsaApi::Tools::Utf8Encode(g_ledger_table),
                            AsaApi::Tools::Utf8Encode(ServerTag()));
        //  prices3sw（2026-10-07）：面板协议里 `||PRICES3|` / `||TIERS|` 两段的发出开关状态（默认 0=不发）
        Log::GetLog()->info("[ZeroARKTrait] panel protocol: emit_prices3={} emit_tiers={} (0 = segment not emitted; ||TIERCOEF| is unaffected)",
                            g_emit_prices3, g_emit_tiers);
        // 旧面板可能自行计算价格；当前协议支持服务端报价，但没有客户端版本握手。
        if (fabs(g_shop_tier_coef[0] - 1.0) > 0.001 ||
            fabs(g_shop_tier_coef[1] - 1.5) > 0.001 ||
            fabs(g_shop_tier_coef[2] - 2.0) > 0.001)
            Log::GetLog()->warn("[ZeroARKTrait] tier coefs {}/{}/{}; legacy clients may calculate a different displayed price; client compatibility is unverified. Verify server quote, display and charge together.",
                                g_shop_tier_coef[0], g_shop_tier_coef[1], g_shop_tier_coef[2]);
    }

    void LoadShopConfig()
    {
        LoadShopPriceTable();
        // settings 必须先于 species 表载入：use_species_default 开关与 species_coef_min/max
        //   在 LoadShopSpeciesTable 的校验和启动日志里就要用（本轮调整了原顺序）
        LoadShopSettings();
        //  traitfix8i（4）：两张表各自有上界（价 ≤1e9、等级系数 ≤1000），但乘积没有联合上界
        //   ⇒ 1e9 × 2 = 2e9 就已经逼近 INT32_MAX(2147483647)，配上物种系数更能越界。
        //   这里只写一条 Info 把风险喊出来（不拒绝、不改任何载入语义、不新增配置键）；
        //   真正的兜底是算价路径上的两道闸：扣费侧 traitfix8h、面板侧 traitfix8i（越界 ⇒ 拒单/回退 0）。
        {
            double maxPrice = 0.0, maxCoef = 0.0;
            for (size_t i = 0; i < g_shop_price_table.size(); ++i)
                if ((double)g_shop_price_table[i].second > maxPrice) maxPrice = (double)g_shop_price_table[i].second;
            for (int ti = 0; ti < 3; ++ti)
                if ((double)g_shop_tier_coef[ti] > maxCoef) maxCoef = (double)g_shop_tier_coef[ti];
            if (maxPrice * maxCoef > (double)INT32_MAX)
                Log::GetLog()->info("[ZeroARKTrait] joint bound: max price {} x max tier coef {} = {} exceeds INT32_MAX ({})"
                                    " -> such cells are refused on the charge path and pushed as 0 on the panel path",
                                    maxPrice, maxCoef, maxPrice * maxCoef, INT32_MAX);
        }
        LoadShopSpeciesTable();
        LoadDiscountTable();       // 权限组折扣表（在 settings 之后，日志里能带上 mode）
        LoadPermissionsApi();      // 官方 Permissions 插件（动态加载，没装也能跑）
        LoadMessages();            // 玩家消息（按 msg_lang 选语言文件）
        // `trait_lang=auto`（留空也认）⇒ 词条名的显示语言跟着 msg_lang 走
        //   为什么：trait_lang 和 msg_lang 是两个独立开关 ⇒ 极易出现"界面英文、词条名中文"的混排
        //   （2026-09-27 真机被主人当场抓到）⇒ 默认一个语言开关管全部，想单独指定再显式填 zh/en
        if (g_shop_trait_lang == L"auto" || g_shop_trait_lang == L"msg" || g_shop_trait_lang.empty())
            g_shop_trait_lang = g_msg_lang;
        Log::GetLog()->info("[ZeroARKTrait] lang: msg={} trait={} (trait_lang=auto 时跟随 msg_lang)",
                            AsaApi::Tools::Utf8Encode(g_msg_lang), AsaApi::Tools::Utf8Encode(g_shop_trait_lang));
        if (g_shop_points_mode == L"file") LoadFilePoints();   // 本地点数文件（零依赖）
        Log::GetLog()->info("[ZeroARKTrait] charge_mode={} points_mode={}",
                            AsaApi::Tools::Utf8Encode(g_charge_mode), AsaApi::Tools::Utf8Encode(g_shop_points_mode));
    }

    // 目标 token：玩家名  或  id:<id1>[:<id2>]
    //  traitfix8d（4a）：id 段整串十进制 + UINT 范围校验 —— 原来直接 _wtoi64 截成低 32 位
    //   再 cast，"id:4294967297:0" 回绕成 "1"，管理加/删、订单、礼包会作用到错误目标。
    //   现在非法值返回 false，调用方明确拒绝（不筛字符、不回绕、不静默收下）。
    bool ParseTargetToken(const std::wstring& tok, Job& j)
    {
        if (tok.size() > 3 && _wcsnicmp(tok.c_str(), L"id:", 3) == 0)
        {
            const std::wstring rest = tok.substr(3);
            const size_t colon = rest.find(L':');
            unsigned int a = 0, b = 0;
            if (colon == std::wstring::npos)
            {
                if (!ParseDinoIdU32(rest, a)) return false;
            }
            else
            {
                if (!ParseDinoIdU32(rest.substr(0, colon), a)) return false;
                if (!ParseDinoIdU32(rest.substr(colon + 1), b)) return false;
            }
            j.by_id = true;
            j.id1 = a;
            j.id2 = b;
            return true;
        }
        j.by_id = false;
        j.by_name = false;
        if (tok.size() > 5 && _wcsnicmp(tok.c_str(), L"name:", 5) == 0)
        {
            j.by_name = true;
            j.name_sub = tok.substr(5);
            return true;
        }
        j.player = tok;
        return true;
    }

    // 所有在线玩家的位置（用于按 DinoID 搜索）
    void CollectPlayerLocs(std::vector<FVector>& out)
    {
        AShooterGameState* gs = AsaApi::GetApiUtils().GetGameState();
        if (gs == nullptr) return;
        TArray<TObjectPtr<APlayerState>>& arr = gs->PlayerArrayField();
        for (int i = 0; i < arr.Num(); ++i)
        {
            APlayerState* ps = arr[i];
            if (ps == nullptr) continue;
            AShooterPlayerState* sps = static_cast<AShooterPlayerState*>(ps);
            AShooterPlayerController* pc = sps->GetShooterController();
            if (pc == nullptr) continue;
            out.push_back(pc->CurrentPlayerCharacterLocationField());
        }
    }

    // （按 DinoID / 名字的搜索改走 SearchState 分片推进，见下方 AdvanceSearch）

    std::wstring DinoNameOnly(APrimalDinoCharacter* d)
    {
        FString tamed = d->TamedNameField();
        std::wstring name = std::wstring(*tamed);
        if (name.empty())
        {
            FString desc = d->DescriptiveNameField();
            name = std::wstring(*desc);
        }
        return name;
    }

    // 逗号/中文逗号分隔
    void SplitComma(const std::wstring& s, std::vector<std::wstring>& out)
    {
        out.clear();
        std::wstring cur;
        for (size_t i = 0; i < s.size(); ++i)
        {
            const wchar_t c = s[i];
            if (c == L',' || c == L'，' || c == L'、' || c == L'|')
            {
                const std::wstring t = Trim(cur);
                if (!t.empty()) out.push_back(t);
                cur.clear();
            }
            else cur += c;
        }
        const std::wstring t = Trim(cur);
        if (!t.empty()) out.push_back(t);
    }

    // 大小写不敏感的子串匹配（用于按名字找龙）
    bool ContainsI(const std::wstring& hay, const std::wstring& needle)
    {
        if (needle.empty() || hay.size() < needle.size()) return false;
        for (size_t i = 0; i + needle.size() <= hay.size(); ++i)
        {
            if (_wcsnicmp(hay.c_str() + i, needle.c_str(), needle.size()) == 0) return true;
        }
        return false;
    }

    std::wstring DinoLabel(APrimalDinoCharacter* d)
    {
        std::wstring name = DinoNameOnly(d);
        if (name.empty()) name = L"(无名)";
        return name + L"  DinoID1=" + std::to_wstring(d->DinoID1Field()) +
               L" DinoID2=" + std::to_wstring(d->DinoID2Field());
    }

    // ------------------------------------------- v1.11.0 附近已驯服龙（搜索 / 显示 / 选定）
    // 服主需求（2026-09-18）：「玩家可以搜索已驯服的附近龙，会显示有多远、ID、玩家自设的名称啥的，
    //   一些龙的信息，然后可以选择龙」。落地：`trait 龙` 列出来（距离/等级/性别/幼体/词条数/归属/
    //   DinoID/名字），`trait 选 <序号>` 选定；选定后 `trait 1`(查词条) 与 `trait 买`(下单算价) 都针对它。
    //   同时提供 `#ZS|DINO|…` 结构化行（`trait 龙 zs` / RCON 带 zs）给将来的客户端 mod 渲染面板。
    struct DinoRef
    {
        unsigned int id1 = 0;
        unsigned int id2 = 0;
        std::wstring name;      // 玩家自设名字（没设则用物种显示名）
        std::wstring species;   // 物种显示名（来自 i18n.ini，用于聊天/列表展示）
        std::wstring blueprint; // 完整蓝图路径（GetBlueprint，用于精确匹配与计价）
        float dist = 0.f;       // cm
        int level = 0;
        bool female = false;
        bool baby = false;
        int traits = 0;
        bool mine = false;      // 与自己同队（自己/部落）
    };

    std::map<std::wstring, std::vector<DinoRef>> g_last_list;   // 玩家名 → 上次列出的一批（供"选 <序号>"）
    std::map<std::wstring, DinoRef>             g_sel;          // 玩家名 → 当前选定

    // 物种名：**优先 DescriptiveName（完整物种名，如 Ankylosaurus）** —— 机器人拿它去匹配身价表；
    // DinoNameTag 只是缩写（Anky），靠子串匹配碰运气 ⇒ 只当兜底。（玩家自设名字走 TamedName，两码事）
    std::wstring DinoSpecies(APrimalDinoCharacter* d)
    {
        if (d == nullptr) return L"";
        FString desc = d->DescriptiveNameField();
        std::wstring s = std::wstring(*desc);
        if (!s.empty()) return s;
        FString tag = d->DinoNameTagField().ToString();
        return std::wstring(*tag);
    }

    std::wstring DinoBlueprint(APrimalDinoCharacter* d)
    {
        if (d == nullptr) return L"";
        FString bp = AsaApi::GetApiUtils().GetBlueprint(d);
        return Trim(std::wstring(*bp));
    }

    std::wstring DinoSpeciesDisplay(APrimalDinoCharacter* d, const std::wstring& bp)
    {
        std::wstring s = SpeciesDisplayByBp(bp);
        if (!s.empty()) return s;
        s = DinoSpecies(d);
        if (!s.empty()) return s;
        return bp;
    }

    int DinoLevelOf(APrimalDinoCharacter* d)
    {
        if (d == nullptr) return 0;
        UPrimalCharacterStatusComponent* st = d->MyCharacterStatusComponentField();
        if (st == nullptr) return 0;
        return st->BaseCharacterLevelField() + (int)st->ExtraCharacterLevelField();
    }

    // 已驯服 = TamingTeamID != 0（野生为 0；SpawnDino(force_tame) 就是给它写这个字段）
    // The octree returns broad-phase candidates. Check exact world distance and tribe first.
    // A bounded heap defers name, species and level lookups until after nearest-N selection.
    std::vector<DinoRef> CollectTamedNear(AShooterPlayerController* pc, float radius, size_t max_n, int* total, bool aliases=false)
    {
        std::vector<DinoRef> out;
        if (total) *total = 0;
        const auto owner = TraitWorld::Resolve(pc);
        FVector loc{};
        if (!owner.id || !TraitWorld::Location(owner.origin,loc) || !std::isfinite(radius) || radius<=0) return out;
        const int team=pc->TargetingTeamField();
        if (!team) return out;
        auto actors = AsaApi::GetApiUtils().GetAllActorsInRange(loc, radius, EServerOctreeGroup::Type::DINOPAWNS);
        TraitWorld::Nearest shortlist(max_n);
        for (int i=0; i<actors.Num(); ++i) {
            auto* a = actors[i];
            if (!a || !a->IsA(APrimalDinoCharacter::StaticClass())) continue;
            auto* d=static_cast<APrimalDinoCharacter*>(a);
            double d2=0;
            if (TraitWorld::Measured(loc,d,radius,d2) && TraitWorld::Candidate(team,d))
                shortlist.Consider(d,d2);
        }
        if (total) *total=shortlist.Count();
        for (const auto& h : shortlist.Sorted()) {
            auto* d=h.dino;
            DinoRef r;
            r.id1=h.a; r.id2=h.b;
            FString tn=d->TamedNameField();
            r.name=std::wstring(*tn);
            r.blueprint=DinoBlueprint(d);
            r.species=DinoSpeciesDisplay(d,r.blueprint);
            if (r.name.empty()) r.name=r.species;
            r.dist=static_cast<float>(std::sqrt(h.squared));
            r.mine=true;
            if (!aliases) {
                r.level=DinoLevelOf(d);
                r.female=d->bIsFemale().Get();
                r.baby=d->bIsBaby().Get();
                r.traits=d->GeneTraitsField().Num();
            }
            out.push_back(std::move(r));
        }
        return out;
    }

    std::wstring SelectedText(const std::wstring& player)
    {
        std::lock_guard<std::mutex> lock(g_mu);
        const std::map<std::wstring, DinoRef>::iterator it = g_sel.find(player);
        if (it == g_sel.end()) return L"（无）";
        return it->second.name + L" [" + it->second.species + L"] id:" +
               std::to_wstring(it->second.id1) + L":" + std::to_wstring(it->second.id2);
    }

    bool GetSelection(const std::wstring& player, DinoRef& out)
    {
        std::lock_guard<std::mutex> lock(g_mu);
        const std::map<std::wstring, DinoRef>::iterator it = g_sel.find(player);
        if (it == g_sel.end()) return false;
        out = it->second;
        return true;
    }

    std::wstring DinoListText(const std::wstring& player, const std::vector<DinoRef>& list,
                              int total, float radius, bool safe = false)
    {
        std::wstring s = L"附近已驯服的龙（半径 " + std::to_wstring((int)radius) + L"cm 共 " +
                         std::to_wstring(total) + L" 只，列前 " + std::to_wstring(list.size()) + L" 只）：";
        for (size_t i = 0; i < list.size(); ++i)
        {
            const DinoRef& r = list[i];
            s += L"\n" + std::to_wstring(i + 1) + L") " + (safe ? ChatSafeValue(r.name) : r.name) + L" [" + (safe ? ChatSafeValue(r.species) : r.species) + L"] Lv" +
                 std::to_wstring(r.level) + (r.female ? L" ♀" : L" ♂") + (r.baby ? L" 幼体" : L"") +
                 L" " + std::to_wstring((long long)(r.dist / 100.f)) + L"m  词条" +
                 std::to_wstring(r.traits) + (r.mine ? L"  自己的" : L"  别人的") +
                 L"  id:" + std::to_wstring(r.id1) + L":" + std::to_wstring(r.id2);
        }
        if (list.empty())
            s += L"\n（半径内没有已驯服的龙 —— 把龙带到身边，或让服主调大 list_radius，现在 "
                 + std::to_wstring((int)radius) + L"cm）";
        s += L"\n选定：trait 选 <序号>   也可以 trait 选 id:<DinoID1>:<DinoID2>   取消：trait 选 0";
        s += L"\n当前已选：" + (safe ? ChatSafeValue(SelectedText(player)) : SelectedText(player));
        return s;
    }

    // 列表发给玩家：人类可读正文；structured=true 时**只**发 `#ZS|DINO|…` 结构化行（给客户端 mod）
    void SendDinoList(AShooterPlayerController* pc, const std::wstring& player, float radius,
                      bool store, bool structured)
    {
        if (pc == nullptr) return;
        int total = 0;
        std::vector<DinoRef> list = CollectTamedNear(pc, radius, (size_t)g_cfg.list_max, &total);
        if (store)
        {
            std::lock_guard<std::mutex> lock(g_mu);
            g_last_list[player] = list;
        }
        if (!structured)
        {
            const std::wstring raw = DinoListText(player, list, total, radius);
            SayRich(pc, DinoListText(player, list, total, radius, true), &raw);
            return;
        }
        Say(pc, L"#ZS|DINOLIST|" + std::to_wstring(total) + L"|" + std::to_wstring(list.size()) + L"|" +
                std::to_wstring((int)radius));
        for (size_t i = 0; i < list.size(); ++i)
        {
            const DinoRef& r = list[i];
            Say(pc, L"#ZS|DINO|" + std::to_wstring(i + 1) + L"|" + std::to_wstring(r.id1) + L"|" +
                    std::to_wstring(r.id2) + L"|" + std::to_wstring((long long)(r.dist / 100.f)) + L"|Lv" +
                    std::to_wstring(r.level) + L"|" + (r.female ? L"F" : L"M") + L"|" +
                    (r.baby ? L"1" : L"0") + L"|" + std::to_wstring(r.traits) + L"|" +
                    (r.mine ? L"1" : L"0") + L"|" + r.species + L"|" + r.name);
        }
    }

    //  第三轮（第 5/6 条）：退款结果如实带给玩家 —— 退成功/退失败都要说清，
    //   免得玩家只看到"发货失败"却不知道钱到底退没退。
    //   口径与 ApplyJobToDino 加词条失败分支（原"已退回 N 点"）一致：
    //     退成功 ⇒ "已退回 N 点"；退失败 ⇒ "退款未完成，已写服务端日志，请联系服主"。
    //   cost<=0 = 这单本来就没扣过费 ⇒ 不提退款（免得误导玩家以为出了问题）。
    //   （RefundJobIfCharged 有前置声明，见 LoadShopSettings 上方；本体定义在 ComputePrice 前）
    //  traitfix8d（3a）：refundedOut 如实带回"退款是否确认成功"—— 调用方据此决定放不放
    //   扣费占位（退款未成 ⇒ 订单仍是未结事项，占位必须保持，防同 key 重复扣费/重复发货）。
    //   cost<=0（从没扣过费）视为"没有未结事项" ⇒ 如实报 true。
    std::wstring RefundResultTail(const Job& j, const std::wstring& reason, bool* refundedOut = nullptr)
    {
        if (j.cost <= 0) { if (refundedOut != nullptr) *refundedOut = true; return L""; }
        if (RefundJobIfCharged(j, reason))
        {
            if (refundedOut != nullptr) *refundedOut = true;
            return L"  （已退回 " + std::to_wstring(j.cost) + L" 点）";
        }
        if (refundedOut != nullptr) *refundedOut = false;
        return L"  （退款未完成，已写服务端日志，请联系服主）";
    }

    // ------------------------------------------------------------------ execute
    // 把任务作用到具体某只龙上（搜寻到目标后调用）
    void ApplyJobToDino(Job& j, APrimalDinoCharacter* dino, AShooterPlayerController* pc)
    {
        bool transientTargetGuard=false, transientSuccess=false;
        if(j.targetGuardKind=="LEGACY") {
            auto* buyerObj=j.buyerController.Get();
            if(!buyerObj || !static_cast<AShooterPlayerController*>(buyerObj)->IsA(AShooterPlayerController::StaticClass()))return;
            auto* buyer=static_cast<AShooterPlayerController*>(buyerObj);
            if(pc!=buyer || !buyer->NetConnectionField().Get() || std::wstring(*buyer->GetEOSId())!=j.eos || !UiPlayerIdentity::Matches(j.buyerPlayerDataId,UiCurrentPlayerDataId(buyer)))return;
        }
        bool guardTargetDuplicate=false;
        if(!j.targetGuardOwner.empty() && (!dino || dino->DinoID1Field()!=j.id1 || dino->DinoID2Field()!=j.id2 ||
            FindUniqueUiDino(j.id1,j.id2,guardTargetDuplicate)!=dino || guardTargetDuplicate || !JobTargetGuardHeld(j))) {
            AuditLog(L"目标租约或恐龙身份不可验证；未调用发货，需人工核对");return;
        }
        if ((j.kind==1 || j.kind==6) && j.targetGuardOwner.empty()) {
            // Historical recovery orders require migration/reconciliation; do not
            // perform a side effect without their corresponding held guard.
            if (j.recover) { Log::GetLog()->warn("[ZeroARKTrait] legacy recovery needs target guard reconciliation"); return; }
            if (!dino) return;
            const unsigned int id1=dino->DinoID1Field(),id2=dino->DinoID2Field();bool duplicate=false;
            if(!id1||FindUniqueUiDino(id1,id2,duplicate)!=dino||duplicate)return;
            const std::string owner=UiNewOrderId();if(owner.empty())return;
            if(!UiTargetAdmissionTable().Reserve(id1,id2,owner)){SayRich(pc,Msg(L"PurchaseBusyText"));return;}
            TargetGuardJournal::TargetRecord guard;guard.owner=owner;guard.kind=j.kind==6?"REDEEM":"ADMIN";
            guard.id1=id1;guard.id2=id2;guard.state="HELD";
            const auto admitted=UiTargetGuard().BeginTarget(guard);
            if(admitted!=TargetGuardJournal::TargetResult::Ok){UiTargetAdmissionTable().Release(id1,id2,owner);SayRich(pc,Msg(admitted==TargetGuardJournal::TargetResult::Busy?L"PurchaseBusyText":L"PurchaseUnavailableText"));return;}
            j.id1=id1;j.id2=id2;j.targetGuardOwner=owner;j.targetGuardKind=guard.kind;transientTargetGuard=true;
        }
        UGeneTraitDefinitions* defs = TraitDefs();
        if (defs == nullptr)
        {
            //  第三轮（第 6 条）：预检到发货之间 GameData 依赖可能失效 ⇒ 这里可能已经扣过费。
            //   原来只发一条 no_gamedata 就 return（没退款、没放掉连点占位）⇒ 玩家白扣钱。
            //   现在：先退款 + 放掉 pending 占位，再 return；消息保留 no_gamedata 并追加退款结果。
            //  traitfix8d（3a）：退款【确认成功】才放占位；退款未成 ⇒ 订单未结，占位保持。
            bool refunded = false;
            const std::wstring refundTail = RefundResultTail(j, L"GameData/TraitDefs 不可用", &refunded);
            if (refunded) DecrementPendingCharge(j);
            if(transientTargetGuard)CloseJobTargetGuard(j,true); // no engine side effect
            SayRich(pc, Msg(L"no_gamedata") + refundTail);
            return;
        }

        if (j.kind == 3)   // 列词条
        {
            TArray<FName>& traits = dino->GeneTraitsField();
            const int max_allowed = defs->GeneTraits_GetMaxAllowedTraitsForThisCreature(dino);
            std::wstring raw = L"目标恐龙：" + DinoLabel(dino) + L"  词条 " + std::to_wstring(traits.Num()) + L" 条 / 上限 " + std::to_wstring(max_allowed) + L" 条：";
            std::wstring s = L"目标恐龙：" + ChatSafeValue(DinoLabel(dino)) + L"  词条 " + std::to_wstring(traits.Num()) +
                             L" 条 / 上限 " + std::to_wstring(max_allowed) + L" 条：";
            for (int i = 0; i < traits.Num(); ++i)
            {
                raw += L"[" + DisplayTraitName(TraitNameOf(traits[i])) + L"] ";
                s += L"[" + ChatSafeValue(DisplayTraitName(TraitNameOf(traits[i]))) + L"] ";
            }
            if (traits.Num() == 0) { s += L"（无）"; raw += L"（无）"; }
            SayRich(pc, s, &raw);
            return;
        }

        FString fail;
        const std::string trait_a = AsaApi::Tools::Utf8Encode(j.trait);   // FName(const char*) 才是 inline 构造
        const std::wstring order_tag = L" | 订单=" + (j.order.empty() ? std::wstring(L"-") : j.order);
        //  traitfix8d（3a）：这一单的未结事项是否已了结 —— 发货成功 / 引擎拒绝但退款确认成功 /
        //   本来就没扣费 ⇒ true（函数尾部放占位）；退款未成 ⇒ false（占位保持，订单未结，
        //   防同 key 重复扣费/重复发货；重试或人工结清后才放）。
        bool chargeResolved = true;
        if (j.kind == 1)
        {
            // traitfix5（修复1）：WAL —— 发货副作用【前】先落 DELIVERING 意图行。
            //   崩在"引擎加词条成功 ⇄ 写 DELIVERED"之间 ⇒ 重启看到 DELIVERING，不盲目补发
            //   （防重复加词条），只审计喊人核对（选择理由见订单日志块顶部注释）。
            // traitfix6（修复2）：意图行落盘失败 ⇒【不许继续副作用】。
            //   为什么不选"照做但打标记"：g_orders_nojournal 是内存集合、重启即丢、启动恢复
            //   流程也不读它 —— 照做后一旦进程崩溃，日志里最后已知状态仍是旧 PENDING ⇒
            //   恢复会自动入队重做 ⇒ 重复补发/重复退款照旧发生。内存标记只能帮人工对账，
            //   不能作为"不会重做"的安全依据，所以必须在副作用前拦下。
            //   处置：不发货，转既有退款路径 —— RefundJobIfCharged 同样先写 REFUNDING 意图行；
            //   若日志仍写不进去，它按修复2同样拦下加点、保持挂起 ⇒ 两条路都不会在
            //   "意图未落盘"时产生副作用。点数结局：退回成功=REFUNDED；被拦=PENDING 待重试。
            if (!j.order.empty() && j.cost > 0 && !OrdersWriteState(j, L"DELIVERING", L"发货开始"))
            {
                OrdersNoteNoJournal(j.order);
                AuditLog(L"挂起订单意图行落盘失败，未发货 | 订单=" + j.order +
                         L" | 状态=DELIVERING | 副作用已拦下，转退款路径（退不成则保持挂起）");
                const bool refunded = RefundJobIfCharged(j, L"意图行落盘失败，未发货");
                ([&](){ const std::wstring rawChatLog =  Msg(L"add_fail",
                            std::wstring(L"订单意图行未落盘，本次未发货") +
                            (refunded ? L"（点数已退回）" : L"（点数挂起待处理，请联系管理员）"),
                            L"  订单号 " + j.order); SayRich(pc, Msg(L"add_fail",
                            std::wstring(L"订单意图行未落盘，本次未发货") +
                            (refunded ? L"（点数已退回）" : L"（点数挂起待处理，请联系管理员）"),
                            L"  订单号 " + ChatSafeValue(j.order)), &rawChatLog); }());
                //  traitfix8d（3a）：退款【确认成功】才放占位；退款未成 ⇒ 订单未结，占位保持。
                if (refunded) DecrementPendingCharge(j);   // 与函数尾部正常出口同款：放掉"连点计数"门
                return;
            }
            const bool ok = defs->GeneTraits_AddInstanceOfGeneTraitIfPossible(
                dino, FName(trait_a.c_str()), j.tier, &fail);
            if(transientTargetGuard)transientSuccess=ok;
            if(j.targetGuardKind=="LEGACY" && j.cost<=0)CloseJobTargetGuard(j,ok);
            const std::wstring detail = L"目标=" + DinoLabel(dino) + L" | 词条=" + j.trait +
                                        L"[" + std::to_wstring(j.tier) + L"]" + order_tag +
                                        L" | 结果=" + (ok ? L"成功" : (L"失败:" + std::wstring(*fail)));
            AuditLog(L"加词条 | " + detail);
            if (ok)
            {
                // traitfix4（R-03）②：发货成功 ⇒ 把挂起订单结成 DELIVERED
                // traitfix5（修复6）：终态写失败要写审计"终态未落盘"（外面必须知道没写成）；
                //   写成功且该订单此前"无日志覆盖" ⇒ 补一条审计解除标记（修复5）
                if (!j.order.empty() && j.cost > 0)
                {
                    if (!OrdersWriteState(j, L"DELIVERED", j.recover ? L"启动补发成功" : L"发货成功"))
                        AuditLog(L"挂起订单终态未落盘 | 订单=" + j.order + L" | 状态=DELIVERED | 需人工对账");
                    else if (OrdersTakeNoJournal(j.order))
                        AuditLog(L"订单此前无挂起记录（落盘失败），现发货终态已落盘 | 订单=" + j.order);
                }
                if (j.recover)
                    AuditLog(L"挂起订单已补发 | 订单=" + j.order + L" | 玩家=" + j.player +
                             L" | 词条=" + j.trait + L"[" + std::to_wstring(j.tier) + L"]");
                ([&](){ const std::wstring rawChatLog =  Msg(L"add_ok", DinoLabel(dino), DisplayTraitName(j.trait),
                            std::to_wstring(j.tier + 1),
                            j.order.empty() ? std::wstring(L"") : (L"  订单号 " + j.order)); SayRich(pc, Msg(L"add_ok", ChatSafeValue(DinoLabel(dino)), ChatSafeValue(DisplayTraitName(j.trait)),
                            std::to_wstring(j.tier + 1),
                            j.order.empty() ? std::wstring(L"") : (L"  订单号 " + ChatSafeValue(j.order))), &rawChatLog); }());
            }
            else
            {
                // Engine false does not prove that no side effect occurred.
                // Keep the guard and order for reconciliation; never auto-refund/replay.
                if(j.targetGuardKind=="LEGACY" && !j.targetGuardOwner.empty()) {
                    CloseJobTargetGuard(j,false);
                    AuditLog(L"加词条结果不明，需人工核账；未自动退款或重发 | 订单="+j.order);
                    SayRich(pc,Msg(L"PurchaseChatReview",ChatSafeValue(DisplayTraitName(j.trait)),
                        std::to_wstring(j.tier+1),std::to_wstring(j.cost),ChatSafeValue(j.order)));
                    return;
                }                // 引擎拒绝（如已满 stack limit）⇒ 把刚扣的点退回去
                const bool refunded = RefundJobIfCharged(j, std::wstring(*fail));
                //  traitfix8d（3a）：退款未成 ⇒ 订单未结（保持挂起待重试），占位不许放
                chargeResolved = refunded;
                const std::wstring tail =
                    (refunded ? (L"  （已退回 " + std::to_wstring(j.cost) + L" 点）") : std::wstring(L"")) + order_tag;
                ([&](){ const std::wstring rawChatLog =  Msg(L"add_fail", std::wstring(*fail), tail); SayRich(pc, Msg(L"add_fail", ChatSafeValue(std::wstring(*fail)), ChatSafeValue(tail)), &rawChatLog); }());
            }
        }
        else if (j.kind == 2)
        {
            // 删除要能吃下"带层级"的名字：存储里的形态是 `Vampiric[2]`
            // 策略：①直接按给定名字删 ②按 词条[0..2] 三种形态试 ③遍历龙身上的实际名字，按基名匹配后用**原样名字**删
            bool ok = defs->GeneTraits_RemoveInstanceOfGeneTraitIfItExists(
                dino, FName(trait_a.c_str()), &fail);
            std::wstring used = j.trait;
            if (!ok)
            {
                for (int tr = 0; tr <= 2 && !ok; ++tr)
                {
                    const std::string n2 = AsaApi::Tools::Utf8Encode(
                        j.trait + L"[" + std::to_wstring(tr) + L"]");
                    FString f2;
                    ok = defs->GeneTraits_RemoveInstanceOfGeneTraitIfItExists(
                        dino, FName(n2.c_str()), &f2);
                    if (ok) used = j.trait + L"[" + std::to_wstring(tr) + L"]";
                    else    fail = f2;
                }
            }
            if (!ok)
            {
                TArray<FName>& traits = dino->GeneTraitsField();
                for (int i = 0; i < traits.Num() && !ok; ++i)
                {
                    const std::wstring full = TraitNameOf(traits[i]);
                    if (full.compare(0, j.trait.size(), j.trait) == 0)   // 基名匹配
                    {
                        const std::string full_a = AsaApi::Tools::Utf8Encode(full);
                        FString f3;
                        ok = defs->GeneTraits_RemoveInstanceOfGeneTraitIfItExists(
                            dino, FName(full_a.c_str()), &f3);
                        if (ok) used = full;
                        else    fail = f3;
                    }
                }
            }

            const std::wstring detail = L"目标=" + DinoLabel(dino) + L" | 词条=" + j.trait +
                                        L"（实删=" + used + L"）" + order_tag +
                                        L" | 结果=" + (ok ? std::wstring(L"成功") : (L"失败:" + std::wstring(*fail)));
            AuditLog(L"删词条 | " + detail);
            if (ok) ([&](){ const std::wstring rawChatLog =  Msg(L"del_ok", DinoLabel(dino), DisplayTraitName(used)); SayRich(pc, Msg(L"del_ok", ChatSafeValue(DinoLabel(dino)), ChatSafeValue(DisplayTraitName(used))), &rawChatLog); }());
            else    ([&](){ const std::wstring rawChatLog =  Msg(L"del_fail", std::wstring(*fail)); SayRich(pc, Msg(L"del_fail", ChatSafeValue(std::wstring(*fail))), &rawChatLog); }());
        }
        else if (j.kind == 6)   // 词条礼包：一次给同一只龙加多条
        {
            int ok_cnt = 0;
            std::wstring detail = L"目标=" + DinoLabel(dino) +
                                  L" | 词条数=" + std::to_wstring(j.bundle.size()) + order_tag;
            for (size_t i = 0; i < j.bundle.size(); ++i)
            {
                FString f2;
                const std::string ta = AsaApi::Tools::Utf8Encode(j.bundle[i].first);
                const bool ok = defs->GeneTraits_AddInstanceOfGeneTraitIfPossible(
                    dino, FName(ta.c_str()), j.bundle[i].second, &f2);
                if (ok) ++ok_cnt;
                detail += L" " + DisplayTraitName(j.bundle[i].first) +
                          L"[" + std::to_wstring(j.bundle[i].second) + L"]=" +
                          (ok ? std::wstring(L"ok") : (L"fail:" + std::wstring(*f2)));
            }
            if(transientTargetGuard)transientSuccess=(ok_cnt==static_cast<int>(j.bundle.size()));
            detail += L" | 成功 " + std::to_wstring(ok_cnt) + L"/" + std::to_wstring(j.bundle.size());
            AuditLog(L"礼包 | " + detail);
            ([&](){ const std::wstring rawChatLog =  Msg(L"bundle_done", std::to_wstring(ok_cnt), std::to_wstring(j.bundle.size()), DinoLabel(dino)); SayRich(pc, Msg(L"bundle_done", std::to_wstring(ok_cnt), std::to_wstring(j.bundle.size()), ChatSafeValue(DinoLabel(dino))), &rawChatLog); }());
        }

        //  v1.23.2（C）：这一单已经送到头（成功/失败上面都处理过）⇒ 放掉"连点计数"这道门
        //  traitfix8d（3a）：kind=1 退款未确认成功时占位保持（chargeResolved=false），
        //   订单仍是未结事项 ⇒ 同 key 新买单继续被预检准入拦住，不会重复扣费/重复发货。
        if(transientTargetGuard)CloseJobTargetGuard(j,transientSuccess);
        if (chargeResolved) DecrementPendingCharge(j);
    }

    // traitfix7（修复6）：定义在下方（DinoOwnedByPlayer 附近），此处先声明 —— 恢复单补发前的归属复核用
    bool DinoOwnedByPlayer(AShooterPlayerController* pc, APrimalDinoCharacter* dino, bool strict);

    //  traitfix7（修复6）：发货前归属复核包装（traitfix-hardening2（②c）扩为【所有扣费购买单】）。
    //   背景：购买时点校验过归属（PluginBuyCore 预检），但预检到真正发货之间跨了 Tick 排队/扣费/搜索，
    //   龙可能在间隔内易主（转卖/换部落）⇒ 直接发货会加到别人的龙上。
    //   适用范围（traitfix-hardening2）：j.recover（启动补发的恢复单）【以及】扣过费的购买单
    //     （kind==1 && cost>0）。管理员命令（kind=2 删词条 / kind=6 礼包 / 未扣费的 kind=1 加·订单）
    //     不在此列，行为不变。
    //   三条分支：
    //     ① 能判定"不属于买家" ⇒ 【不发货、也不退费】，订单保持挂起，审计"发货目标已易主，需人工核对"
    //        （订单在日志里仍是 PENDING，重启会再复核一次）；
    //     ② 判不了（买家不在线 / 玩家队伍字段读不出或为 0） ⇒ 【保守挂起】—— 不发货、不退费，
    //        订单保持挂起，走现有"挂起/人工结清"路径（重启再复核；占位保持，人工结清放行）。
    //        traitfix-hardening2：原来恢复单在分支②会"按购买时校验补发"、普通单直接发；现在统一保守，
    //        宁可挂起交人工，也不把词条发到无法确认归属的目标上。
    //     ③ 属于买家 ⇒ 照常发货（无额外审计）。
    //   复用 DinoOwnedByPlayer(pc, dino, strict=true) 作最终判定；能否判定以
    //   "pc 拿得到 且 玩家队伍字段非 0"为准（与该函数 strict=true 的拒绝条件对齐）。
    // traitfix8（2）：分支①的审计节流 —— 订单保持 PENDING ⇒ 每次启动复核都会再记一条
    //   "补发目标已易主"审计，反复重启会按次数累积（traitfix7 复验 §6 指出）。
    //   节流：恢复单同一订单号在同一轮启动周期（进程生命周期）内只记一次审计；重复复核时不再
    //   追加审计行，但控制台 warn 保留（每次都喊，不依赖审计）。普通购买单只发一次货，无需节流。
    //   集合只增不减：单量级 = 卡在易主状态的订单数，量小，不值得做清理。
    static std::mutex g_recover_gate_mu;
    static std::set<std::wstring> g_recover_gate_audited;

    //  A1（★追加要求，服主 2026-10-07）：被拦下那一刻取"扣费占位"的【只读快照】给日志用 ——
    //   让被拦下这条路径的日志能如实写出"占位当时的状态（仍在占 / 无）"。
    //   只读，绝不改占位（fail-closed：占位照旧保持）；锁只用 g_push_mu，出函数即释放。
    std::wstring PendingChargeStateText(const Job& j)
    {
        if (j.eos.empty()) return L"无（该单无占位键域）";
        const std::wstring pk = PendingKey(j.eos, j.trait, j.id1, j.id2);
        std::lock_guard<std::mutex> lk(g_push_mu);
        std::map<std::wstring, int>::const_iterator it = g_pending_charge.find(pk);
        if (it == g_pending_charge.end() || it->second <= 0) return L"无（已结清）";
        return L"仍在占（x" + std::to_wstring(it->second) + L"）";
    }

    //  A1（hy4 复核必修）：发货前归属复核【拦下】订单后的统一收尾 ——
    //   背景：hardening2 把归属复核从"恢复单"扩到"普通扣费购买单"后，拦下那一刻只审计+warn，
    //     既不发货、不退费、不放占位、也不给玩家任何回执 ⇒ 玩家"付了钱、什么都没发生、
    //     再来一次还被占位挡住"。fail-closed 语义是对的（不确认归属就不发货），缺的是收尾。
    //   本函数只做收尾，不动并发/队列/占位口径：
    //     ① 回执：在线直接说；不在线排队（NotifyLater，上线即推）—— 让玩家知道"被挂起、找管理员"；
    //     ② 落挂起状态：订单写 PENDING + 原因（沿用现有"挂起/人工结清"路径，不新造机制）；
    //     ③ 占位【保持】：不调用 DecrementPendingCharge（fail-closed 不许因为收尾而放占位）。
    //   订单在 `Trait 占位` 列表里可见（占位键未清 ⇒ 关联订单号可查），人工结清走 `Trait 占位 清`。
    void HoldBlockedOrderForOwnership(Job& j, AShooterPlayerController* pc, const std::wstring& reason)
    {
        // ② 挂起状态（带原因）—— 落盘失败要喊人（与既有 OrdersWriteState 失败口径一致）
        if (!j.order.empty() && !OrdersWriteState(j, L"PENDING", reason))
            AuditLog(L"挂起订单状态行落盘失败 | 订单=" + j.order +
                     L" | 想写 PENDING（发货前归属复核未通过）未成 | 需人工对账");
        // ① 回执：在线直接发；离线排队（沿用 NotifyLater，上线即推）
        const std::wstring receipt = Msg(L"deliver_held", j.order.empty() ? std::wstring(L"-") : j.order);
        const std::wstring safeReceipt = Msg(L"deliver_held", j.order.empty() ? std::wstring(L"-") : ChatSafeValue(j.order));
        if (pc != nullptr) SayRich(pc, safeReceipt, &receipt);
        else               NotifyJobBuyer(j, receipt, &safeReceipt);
    }

    //  A1（hy4 复核必修）：发货前归属复核的处置结果 —— 让调用点能把"被拦下"如实传回上层记账/记日志
    //   （原来返回 void，拦下与否上层无从得知）。不改并发与队列结构。
    enum class DeliveryGateOutcome
    {
        Delivered,                 // 分支③：属于买家（或非 gated 单）⇒ 照常发货
        HeldOwnershipChanged,      // 分支①：能判定"不属于买家" ⇒ 拦下
        HeldOwnershipUnverifiable  // 分支②：判不了（买家不在线 / 队伍字段 0）⇒ 拦下
    };
    DeliveryGateOutcome ApplyJobToDinoWithRecoverGate(Job& j, APrimalDinoCharacter* dino, AShooterPlayerController* pc)
    {
        if(j.targetGuardKind=="LEGACY") {
            auto* buyerObj=j.buyerController.Get();
            if(!buyerObj||!static_cast<AShooterPlayerController*>(buyerObj)->IsA(AShooterPlayerController::StaticClass()))return DeliveryGateOutcome::HeldOwnershipUnverifiable;
            auto* buyer=static_cast<AShooterPlayerController*>(buyerObj);
            if(!buyer->NetConnectionField().Get()||std::wstring(*buyer->GetEOSId())!=j.eos||!UiPlayerIdentity::Matches(j.buyerPlayerDataId,UiCurrentPlayerDataId(buyer)))return DeliveryGateOutcome::HeldOwnershipUnverifiable;
            pc=buyer; // never route ownership or private replies through a name lookup
        }
        //  traitfix-hardening2（②c）：只有"恢复单"或"扣过费的购买单"才走最终归属复核
        const bool gated = j.recover || (j.kind == 1 && j.cost > 0);
        if (!gated)
        {
            ApplyJobToDino(j, dino, pc);
            return DeliveryGateOutcome::Delivered;
        }
        if (pc == nullptr) pc = FindPlayer(j.player);   // 搜索路径可能传了空，再找一次
        const std::wstring order_tag = L" | 订单=" + (j.order.empty() ? std::wstring(L"-") : j.order);
        if (pc != nullptr && pc->TargetingTeamField() != 0)
        {
            if (!DinoOwnedByPlayer(pc, dino, true))
            {
                // 分支①：能判定出"不属于买家" ⇒ 不发货、不退费，保持挂起交人工
                // traitfix8（2）：恢复单审计每启动周期只记一次（见函数上方注释）
                bool gateAudit = true;
                if (j.recover)
                {
                    std::lock_guard<std::mutex> lk(g_recover_gate_mu);
                    gateAudit = g_recover_gate_audited.insert(j.order).second;
                }
                //  ★追加要求（服主 2026-10-07）：被拦下这条路径必须有日志，字段齐全 ——
                //   订单号 · 玩家EOS · 龙id1:id2 · 词条 · 层级 · 费用 · 拦截原因 · 占位当时状态。
                const std::wstring reasonShort1 = L"归属不符";                                  // 拦截原因（归属不符）
                const std::wstring holdState1 = PendingChargeStateText(j);                      // 只读快照，占位不变
                if (gateAudit)
                    AuditLog(L"订单挂起（归属不明）| 订单=" + (j.order.empty() ? std::wstring(L"-") : j.order) +
                             L" | 玩家=" + j.player + L" | EOS=" + (j.eos.empty() ? std::wstring(L"-") : j.eos) +
                             L" | 龙=" + std::to_wstring(j.id1) + L":" + std::to_wstring(j.id2) +
                             L" | 词条=" + j.trait + L"[" + std::to_wstring(j.tier) + L"]" +
                             L" | 费用=" + std::to_wstring(j.cost) +
                             L" | 原因=" + reasonShort1 + L"（发货目标已易主，无法确认归属）" +
                             L" | 占位=" + holdState1 +
                             L" | 处置=不发货、不退费，订单保持挂起（重启会再复核）");
                Log::GetLog()->warn("[ZeroARKTrait] delivery BLOCKED: order={} player_eos={} dino={} trait={}[{}] cost={} reason={} pending={} - manual check required",
                                    AsaApi::Tools::Utf8Encode(j.order.empty() ? std::wstring(L"-") : j.order),
                                    AsaApi::Tools::Utf8Encode(j.eos.empty() ? std::wstring(L"-") : j.eos),
                                    AsaApi::Tools::Utf8Encode(std::to_wstring(j.id1) + L":" + std::to_wstring(j.id2)),
                                    AsaApi::Tools::Utf8Encode(j.trait), j.tier, j.cost,
                                    AsaApi::Tools::Utf8Encode(reasonShort1), AsaApi::Tools::Utf8Encode(holdState1));
                // A1：收尾（回执 + 落挂起状态 + 占位保持）
                HoldBlockedOrderForOwnership(j, pc, L"发货前归属复核未通过：归属不符（目标已易主）");
                return DeliveryGateOutcome::HeldOwnershipChanged;
            }
            ApplyJobToDino(j, dino, pc);   // 分支③：属于买家，照常发货
            return DeliveryGateOutcome::Delivered;
        }
        // 分支②：判不了（买家不在线 / 玩家队伍字段读不出或为 0） ⇒ 【保守挂起】不发货、不退费
        //  ★追加要求（服主 2026-10-07）：被拦下这条路径必须有日志，字段齐全（同分支①）。
        const std::wstring reasonShort2 = pc == nullptr ? std::wstring(L"买家离线")
                                                        : std::wstring(L"队伍字段读 0");     // 拦截原因
        const std::wstring holdState2 = PendingChargeStateText(j);                          // 只读快照，占位不变
        AuditLog(L"订单挂起（归属不明）" + order_tag +
                 L" | 玩家=" + j.player + L" | EOS=" + (j.eos.empty() ? std::wstring(L"-") : j.eos) +
                 L" | 龙=" + std::to_wstring(j.id1) + L":" + std::to_wstring(j.id2) +
                 L" | 词条=" + j.trait + L"[" + std::to_wstring(j.tier) + L"]" +
                 L" | 费用=" + std::to_wstring(j.cost) +
                 L" | 原因=" + reasonShort2 + L"（发货时无法复核归属，无法确认归属）" +
                 L" | 占位=" + holdState2 +
                 L" | 处置=不发货、不退费，订单保持挂起 | 需人工核对");
        Log::GetLog()->warn("[ZeroARKTrait] delivery BLOCKED: order={} player_eos={} dino={} trait={}[{}] cost={} reason={} pending={} - manual check required",
                            AsaApi::Tools::Utf8Encode(j.order.empty() ? std::wstring(L"-") : j.order),
                            AsaApi::Tools::Utf8Encode(j.eos.empty() ? std::wstring(L"-") : j.eos),
                            AsaApi::Tools::Utf8Encode(std::to_wstring(j.id1) + L":" + std::to_wstring(j.id2)),
                            AsaApi::Tools::Utf8Encode(j.trait), j.tier, j.cost,
                            AsaApi::Tools::Utf8Encode(reasonShort2), AsaApi::Tools::Utf8Encode(holdState2));
        // A1：收尾（回执 + 落挂起状态 + 占位保持）
        HoldBlockedOrderForOwnership(j, pc,
            pc == nullptr ? std::wstring(L"发货前归属复核未通过：买家离线")
                          : std::wstring(L"发货前归属复核未通过：队伍字段读 0"));
        return DeliveryGateOutcome::HeldOwnershipUnverifiable;
    }

    // 立刻可完成的：目标用玩家名（取该玩家最近的龙，代价小） / 或查单（不需要目标）
    // ------------------------------------------------- v1.9.7 「面板」：客户端对话框（F2 面板的地基）
    //  为什么必须走客户端对话框：插件跑在**服务器**进程里，服务器自己 new 的 UMG widget 只会活在
    //   服务器进程里（那儿没有玩家的屏幕）⇒ 想上玩家的屏，只能调 `Client*` 这类 RPC（在客户端执行）。
    //   `ClientDisplayNotificationDialog(Message, Title, …)` = 游戏自带的客户端对话框 先拿它当地基。
    //  关于 F2：**服务器看不到远程客户端的按键**（按键状态不上传；SDK 里 FKey 还是不透明结构，
    //   连构造一个 "F2" 都做不到）⇒ 本版入口 = 聊天 `trait 5`（或控制台/RCON `Trait 面板 <玩家>`）。
    // v1.9.8：面板标题/正文（机器人可用 `Trait 面板文本` 推送覆盖；空则用内置示例文案）
    std::wstring g_panel_title = L"词条商店";
    std::wstring g_panel_body;
    // 线程修复（问题一）：g_panel_body 由命令回调线程（Trait 面板文本，原 3187-3188 行）写、
    //   Tick 线程（ShowTraitPanel，玩家 trait 5）读 ⇒ 必须加锁
    static std::mutex g_panel_mu;

    void ShowTraitPanel(AShooterPlayerController* pc, bool auto_close = false)
    {
        if (pc == nullptr) return;
        const std::wstring who = std::wstring(*AsaApi::GetApiUtils().GetSteamName(pc));
        const FString title(g_panel_title.c_str());
        const std::wstring sample =
            L"这一行是**服务器推到你屏幕上的客户端对话框** ✓（面板地基已通）\n"
            L"\n"
            L"· 嗜血(Vampiric) T2 @ 霸王龙 ≈ 3024 点\n"
            L"· 突变-近战 T2 @ 南方巨兽龙 ≈ 13200 点\n"
            L"· 完整价目：机器人里发 /词条价（例：/词条价 霸王龙）\n"
            L"\n"
            L"下一步：机器人可推整张价目到这里（Trait 面板文本）；点选下单需要客户端侧能力（待定）";
        std::wstring bodyw;
        { std::lock_guard<std::mutex> lk(g_panel_mu); bodyw = g_panel_body; }   // 线程修复：加锁取正文
        if (bodyw.empty()) bodyw = sample;
        const FString msg(bodyw.c_str());
        Log::GetLog()->info("[ZeroARKTrait] 面板 → 玩家 [{}]：发客户端对话框（bAutoClose={}）",
                            AsaApi::Tools::Utf8Encode(who), auto_close ? 1 : 0);
        // 参数顺序：(Message, Title, bIsError, OnOkGoToMainMenu, bAutoClose, bCanBeTop, bHideXBoxFooter)
        pc->ClientDisplayNotificationDialog(&msg, &title, false, false, auto_close, true, false);
        SayRich(pc, L"[ZeroARKTrait] 面板已发送（没弹窗就把这条反馈给服主）", nullptr, false);
        AuditLog(L"面板 | 玩家=" + who);
    }

    void RunJobNow(Job& j)
    {
        if (j.kind == 7)   // 查单：直接回审计内容
        {
            Say(nullptr, QueryAuditByOrder(j.order));
            return;
        }

        if (j.kind == 11)   // v1.9.2 无敌（走 cheat manager 的 CheatAction）
        {
            AShooterPlayerController* pc_g = FindPlayer(j.player);
            if (pc_g == nullptr) { Say(nullptr, Msg(L"no_player_found", j.player)); return; }
            UShooterCheatManager* cm = AsaApi::GetApiUtils().GetCheatManagerByPC(pc_g);
            if (cm == nullptr) { SayRich(pc_g, Msg(L"no_cheatmanager")); return; }
            FString g1(L"God");            FString g2(L"InfiniteStats");
            cm->CheatAction(&g1);
            cm->CheatAction(&g2);
            SayRich(pc_g, Msg(L"cheat_on"));
            AuditLog(L"无敌 | 玩家=" + j.player + L" | 已下发 God+InfiniteStats（无返回值）");
            return;
        }

        if (j.kind == 13)  // v1.11.0 附近已驯服龙列表（发到该玩家屏幕；tier!=0 ⇒ 只发结构化行）
        {
            AShooterPlayerController* pc_l = FindPlayer(j.player);
            if (pc_l == nullptr) { Say(nullptr, Msg(L"no_player_found", j.player)); return; }
            const std::wstring who = std::wstring(*AsaApi::GetApiUtils().GetSteamName(pc_l));
            const float rad = (j.radius > 0.f) ? j.radius : g_cfg.list_radius;
            SendDinoList(pc_l, who, rad, true, j.tier != 0);
            AuditLog(L"龙列表 | 玩家=" + j.player + L" | 半径=" + std::to_wstring((int)rad));
            return;
        }

        if (j.kind == 12)  // v1.9.7 面板：给该玩家弹客户端对话框（tier!=0 ⇒ bAutoClose 自动关）
        {
            AShooterPlayerController* pc_p = FindPlayer(j.player);
            if (pc_p == nullptr) { Say(nullptr, Msg(L"no_player_found", j.player)); return; }
            ShowTraitPanel(pc_p, j.tier != 0);
            return;
        }

        const std::wstring order_tag = L" | 订单=" + (j.order.empty() ? std::wstring(L"-") : j.order);
        const std::wstring what = (j.kind == 2) ? L"删词条" : ((j.kind == 6) ? L"礼包" : L"加词条");
        const std::wstring trait_part = (j.kind == 6)
            ? (L" | 词条数=" + std::to_wstring(j.bundle.size()) + order_tag)
            : (L" | 词条=" + j.trait + L"[" + std::to_wstring(j.tier) + L"]" + order_tag);

        //  v1.23.2（A）：按 DinoID 的购买单 —— 先"在这些 actor 里直找"，找不到才回退分片搜索
        //   为什么必须这样：面板下单带的是玩家选定的那只龙的 ID，而老代码只把 id1/id2 塞进任务、
        //   没置 by_id/by_name ⇒ 走到下面 NearestDino ⇒ 词条加到离玩家最近的那只
        //   （2026-09-26 19:17-19:18 审计里两只龙名不同 = 铁证）
        if (j.kind == 1 && j.id1 != 0)
        {
            APrimalDinoCharacter* pd = FindDinoById(j.id1, j.id2);
            if (pd != nullptr)
            {
                // traitfix7（修复6）：恢复单补发前先复核归属（普通单直通）
                // A1：复核结果如实传回上层（被拦下时记一行日志；收尾在 gate 内完成）
                const DeliveryGateOutcome gateById = ApplyJobToDinoWithRecoverGate(j, pd, j.targetGuardKind=="LEGACY" ? static_cast<AShooterPlayerController*>(j.buyerController.Get()) : FindPlayer(j.player));
                if (gateById != DeliveryGateOutcome::Delivered)
                    Log::GetLog()->info("[ZeroARKTrait] delivery gate HELD (by-id path): order={} outcome={}",
                                        AsaApi::Tools::Utf8Encode(j.order.empty() ? std::wstring(L"-") : j.order),
                                        (int)gateById);
                return;
            }
            StartSearch(j);   // 不在当前 actor 列表里 ⇒ 交给分片搜索（按 DinoID 扫）
            return;
        }

        AShooterPlayerController* pc = j.targetGuardKind=="LEGACY" ? static_cast<AShooterPlayerController*>(j.buyerController.Get()) : FindPlayer(j.player);
        if (pc == nullptr)
        {
            AuditLog(what + L" | 目标玩家=" + j.player + trait_part + L" | 结果=失败:玩家不在线");
            //  第三轮（第 5 条）：退款结果要如实带给玩家（退成功/退失败都说清）
            //  traitfix8d（3a）：退款【确认成功】才放占位；退款未成 ⇒ 订单未结，占位保持。
            bool refunded = false;
            const std::wstring refundTail = RefundResultTail(j, L"玩家不在线", &refunded);   // 扣过的点退回去
            if (refunded) DecrementPendingCharge(j);    //  v1.23.2（C）：连点计数也放掉
            // 人不在线 ⇒ 把"失败 + 原因"排进待发队列，他一上线立刻推给他
            const std::wstring offlineRaw = Msg(L"notify_offline", j.order.empty() ? std::wstring(L"-") : j.order, j.trait.empty() ? std::wstring(L"-") : DisplayTraitName(j.trait)) + refundTail;
            const std::wstring offlineSafe = Msg(L"notify_offline", j.order.empty() ? std::wstring(L"-") : ChatSafeValue(j.order), j.trait.empty() ? std::wstring(L"-") : ChatSafeValue(DisplayTraitName(j.trait))) + refundTail;
            NotifyJobBuyer(j, offlineRaw, &offlineSafe);
            // v1.9.2：**订单（机器人下单）不再全服喊** —— 找不到人就没人可通知，
            // 结果已经写进审计（机器人会 `Trait 查单` 回查并告诉玩家/退点）。
            // 商店消息只该进游戏里的个人；手动/控制台加的仍保留原提示。
            if (j.order.empty()) Say(nullptr, Msg(L"no_player_found", j.player));
            return;
        }
        APrimalDinoCharacter* dino = NearestDino(pc, g_cfg.near_radius);
        if (dino == nullptr)
        {
            AuditLog(what + L" | 目标玩家=" + j.player + trait_part + L" | 结果=失败:附近无恐龙");
            //  第三轮（第 5 条）：退款结果要如实带给玩家（退成功/退失败都说清）
            //  traitfix8d（3a）：退款【确认成功】才放占位；退款未成 ⇒ 订单未结，占位保持。
            bool refunded = false;
            const std::wstring refundTail = RefundResultTail(j, L"附近无恐龙", &refunded);   // 扣过的点退回去
            if (refunded) DecrementPendingCharge(j);    //  v1.23.2（C）
            SayRich(pc, Msg(L"no_dino_near", std::to_wstring((int)g_cfg.near_radius)) + refundTail);
            return;
        }
        // traitfix7（修复6）：恢复单补发前先复核归属
        // A1：复核结果如实传回上层（被拦下时记一行日志；收尾在 gate 内完成）
        const DeliveryGateOutcome gateNear = ApplyJobToDinoWithRecoverGate(j, dino, pc);
        if (gateNear != DeliveryGateOutcome::Delivered)
            Log::GetLog()->info("[ZeroARKTrait] delivery gate HELD (nearest path): order={} outcome={}",
                                AsaApi::Tools::Utf8Encode(j.order.empty() ? std::wstring(L"-") : j.order),
                                (int)gateNear);
    }

    // 按 DinoID / 名字搜索：**分片推进**，每 Tick 最多查 scan_budget 个 actor（保护服务器）
    void StartSearch(const Job& j)
    {
        g_search = SearchState();
        g_search.active = true;
        g_search.job = j;
        g_search.by_name = j.by_name;
        g_search.name = j.name_sub;
        g_search.started = GetTickCount64();
        g_search.last_report = g_search.started;
        SearchPkSet(j);   // traitfix8f（条二）：登记搜索任务的占位键（`Trait 占位` 在途判定用）
    }

    void AdvanceSearch()
    {
        SearchState& s = g_search;
        if(s.job.targetGuardKind=="LEGACY") {
            auto* buyerObj=s.job.buyerController.Get();
            if(!buyerObj || !static_cast<AShooterPlayerController*>(buyerObj)->IsA(AShooterPlayerController::StaticClass())) {s.active=false;SearchPkClear();return;}
            auto* buyer=static_cast<AShooterPlayerController*>(buyerObj);
            if(!buyer->NetConnectionField().Get()||std::wstring(*buyer->GetEOSId())!=s.job.eos||!UiPlayerIdentity::Matches(s.job.buyerPlayerDataId,UiCurrentPlayerDataId(buyer))) {s.active=false;SearchPkClear();return;}
        }
        if (s.locs.empty()) CollectPlayerLocs(s.locs);

        int budget = g_cfg.scan_budget;
        while (budget > 0)
        {
            //  第三轮（R-05 残余）：硬终局 —— 一次搜索累计扫描数 / 耗时超过上限时强制收尾。
            //   为什么必须加：上面的"每 Tick 预算"只保证单 Tick 不卡，但只要某个玩家半径内
            //   actor 数 > scan_budget，游标每 Tick 归零（见下方 R-05 修复，这条规矩不许动）
            //   就会永远重扫前缀 ⇒ 到不了后段与下一个玩家 ⇒ 不命中、不结束、不退点，
            //   pending 占位还卡死该玩家同龙同词条的再次下单，且原来没有任何超时。
            //   超限 ⇒ 走下面已有的"搜索未命中"路径（退款 / 放占位 / 通知玩家），
            //   并在日志与审计里写明"超限结束"，与"扫完没找到"区分。
            //   红线：这里【不】缓存 actor 快照跨 Tick 复用（TArray 里的裸指针跨 Tick 可能悬垂），
            //   也【不】改"每取新快照游标归零"的规矩 —— 只加"到点就按未命中收尾"这一道闸。
            const unsigned long long elapsedMs = GetTickCount64() - s.started;
            const bool overActors = (g_cfg.search_max_actors > 0 && s.scanned >= g_cfg.search_max_actors);
            const bool overTime = (g_cfg.search_timeout_sec > 0 &&
                                   elapsedMs >= (unsigned long long)g_cfg.search_timeout_sec * 1000ULL);
            if ((overActors || overTime) && !s.over_limit)
            {
                s.over_limit = true;
                Log::GetLog()->warn("[ZeroARKTrait] search hit hard limit -> force-ending: scanned={} elapsed_ms={} max_actors={} timeout_sec={} (0 = unlimited)",
                                    s.scanned, (int)elapsedMs, g_cfg.search_max_actors, g_cfg.search_timeout_sec);
            }
            if (s.over_limit)
            {
                // 直接到玩家列表末尾 ⇒ 下一圈进"未命中/全图兜底"分支收尾（照常先试一次全图按 ID）
                s.player_idx = (int)s.locs.size();
                s.actors = TArray<AActor*>();
                s.actor_cursor = 0;
            }

            if (s.player_idx >= (int)s.locs.size())
            {
                // ---- v1.24.2：分片搜索耗尽后，再做一次【全图按 ID 查找】兜底 ----
                //   2026-09-30 真机定案（玩家"扣了点、词条没到"）：分片搜索只扫
                //   `GetAllActorsInRange(每个在线玩家的位置, id_search_radius=15000≈150 米)`，
                //   而**预检**用的是 FindDinoById（`GetAllActorsOfClass` ⇒ **全世界**）⇒
                //   龙在基地/圈养区、人跑到别处时 ⇒ **预检通过（能扣费）、发货搜索永远扫不到** ✗
                //   叠加"db 模式发货失败不退费" ⇒ 玩家白扣钱 ✓
                //   ⇒ 兜底：全图按 ID 命中就照常发货；真找不到才走原来的失败+退费路径 ✓
                if (!s.by_name && s.job.id1 != 0)
                {
                    APrimalDinoCharacter* dnFallback = FindDinoById(s.job.id1, s.job.id2);
                    if (dnFallback != nullptr)
                    {
                        const std::wstring fb = std::to_wstring(s.job.id1) + L":" + std::to_wstring(s.job.id2);
                        AuditLog(L"搜索兜底命中（全图按 ID） | 目标=" + fb +
                                 L" | 分片已扫=" + std::to_wstring(s.scanned));
                        Log::GetLog()->info("[ZeroARKTrait] search fallback hit (global id lookup) {} scanned={}",
                                            AsaApi::Tools::Utf8Encode(fb), s.scanned);
                        s.active = false;
                        // traitfix7（修复6）/ A1：复核结果如实传回上层（被拦下时记一行日志；收尾在 gate 内完成）
                        const DeliveryGateOutcome gateFb = ApplyJobToDinoWithRecoverGate(s.job, dnFallback, (s.job.targetGuardKind=="LEGACY" ? static_cast<AShooterPlayerController*>(s.job.buyerController.Get()) : FindPlayer(s.job.player)));
                        if (gateFb != DeliveryGateOutcome::Delivered)
                            Log::GetLog()->info("[ZeroARKTrait] delivery gate HELD (search fallback path): order={} outcome={}",
                                                AsaApi::Tools::Utf8Encode(s.job.order.empty() ? std::wstring(L"-") : s.job.order),
                                                (int)gateFb);
                        SearchPkClear();   // 发货执行体返回后才结束在途快照，覆盖窗口 B
                        return;
                    }
                }
                const unsigned long long ms = GetTickCount64() - s.started;
                const std::wstring who = s.by_name ? s.name
                    : (std::to_wstring(s.job.id1) + L":" + std::to_wstring(s.job.id2));
                //  第三轮（R-05 残余）：超限收尾要在消息/审计里与"扫完没找到"分辨得出
                const std::wstring miss = Msg(L"search_miss", who, std::to_wstring(s.scanned),
                                              std::to_wstring((int)(ms / 1000)),
                                              std::to_wstring((int)g_cfg.id_search_radius)) +
                    (s.over_limit ? L"（搜索超限中止，未扫完全部目标）" : L"");
                //  第三轮（第 5 条）：退款结果要如实带给玩家（退成功/退失败都说清）
                //  traitfix8d（3a）：退款【确认成功】才放占位；退款未成 ⇒ 订单未结，占位保持。
                bool refunded = false;
                const std::wstring refundTail = RefundResultTail(s.job, L"按 DinoID 没找到那只龙", &refunded);
                AShooterPlayerController* pc_m = (s.job.targetGuardKind=="LEGACY" ? static_cast<AShooterPlayerController*>(s.job.buyerController.Get()) : FindPlayer(s.job.player));
                const std::wstring rawMiss = miss + refundTail;
                const std::wstring safeMiss = Msg(L"search_miss", ChatSafeValue(who), std::to_wstring(s.scanned), std::to_wstring((int)(ms / 1000)), std::to_wstring((int)g_cfg.id_search_radius)) + (s.over_limit ? L"（搜索超限中止，未扫完全部目标）" : L"") + refundTail;
                if (pc_m != nullptr) SayRich(pc_m, safeMiss, &rawMiss); else NotifyJobBuyer(s.job, rawMiss, &safeMiss);
                // 搜索没命中 = 这单发不出去 ⇒ 已扣的点必须退（原来不退 = 白扣）
                if (refunded) DecrementPendingCharge(s.job);
                AuditLog(std::wstring(s.over_limit ? L"搜索超限结束" : L"搜索未命中") + L" | " +
                         std::wstring(s.by_name ? L"按名字=" : L"按DinoID=") +
                         (s.by_name ? s.name : (std::to_wstring(s.job.id1) + L":" + std::to_wstring(s.job.id2))) +
                         L" | 已扫=" + std::to_wstring(s.scanned) + L" | 耗时秒=" + std::to_wstring((int)(ms / 1000)) +
                         (s.over_limit ? (L" | 上限: max_actors=" + std::to_wstring(g_cfg.search_max_actors) +
                                          L" timeout_sec=" + std::to_wstring(g_cfg.search_timeout_sec)) : L""));
                s.active = false;
                SearchPkClear();   // traitfix8f（条二）：搜索结束 ⇒ 在途快照清空
                return;
            }

            s.actors = AsaApi::GetApiUtils().GetAllActorsInRange(
                s.locs[s.player_idx], g_cfg.id_search_radius, EServerOctreeGroup::Type::DINOPAWNS);

            //  修复（R-05）：actor_cursor 只对"当前这份快照"有意义 ——
            //   s.actors 每一轮 while 都重新取一份新快照，而游标却跨 Tick 保留 ⇒
            //   游标指向的是另一份数组：本 Tick 会跳过新快照的前 N 只（漏扫）；
            //   新快照比游标短时 2068 行立刻换玩家、整段跳过，最后误判"没找到"给玩家退费。
            //   改法：每取一份新快照，游标一律归零、从快照头重扫。
            //   · 漏扫：不可能 —— 任何快照都从 0 扫到尾（或扫到预算用尽，下个 Tick 重取后仍从头）。
            //   · 重复扫：预算用尽中断后，下个 Tick 会对新快照从头再扫，已扫过的 actor 可能被
            //     重查一遍 —— 命中判定是纯只读比较，重复扫无害，且每 Tick 有 scan_budget 硬上限兜底。
            s.actor_cursor = 0;

            for (; s.actor_cursor < s.actors.Num() && budget > 0; ++s.actor_cursor, --budget, ++s.scanned)
            {
                AActor* a = s.actors[s.actor_cursor];
                if (a == nullptr) continue;
                APrimalDinoCharacter* d = static_cast<APrimalDinoCharacter*>(a);

                bool hit = false;
                if (s.by_name)
                {
                    const std::wstring nm = DinoNameOnly(d);
                    hit = !s.name.empty() && ContainsI(nm, s.name);
                }
                else
                {
                    hit = (d->DinoID1Field() == s.job.id1) &&
                          (s.job.id2 == 0 || d->DinoID2Field() == s.job.id2);
                }

                if (hit)
                {
                    // 按 DinoID 找到的龙也要把结果回给玩家（原来传 nullptr ⇒ 玩家看不到结果）
                    // traitfix7（修复6）/ A1：复核结果如实传回上层（被拦下时记一行日志；收尾在 gate 内完成）
                    const DeliveryGateOutcome gateHit = ApplyJobToDinoWithRecoverGate(s.job, d, (s.job.targetGuardKind=="LEGACY" ? static_cast<AShooterPlayerController*>(s.job.buyerController.Get()) : FindPlayer(s.job.player)));
                    if (gateHit != DeliveryGateOutcome::Delivered)
                        Log::GetLog()->info("[ZeroARKTrait] delivery gate HELD (search hit path): order={} outcome={}",
                                            AsaApi::Tools::Utf8Encode(s.job.order.empty() ? std::wstring(L"-") : s.job.order),
                                            (int)gateHit);
                    const unsigned long long ms = GetTickCount64() - s.started;
                    Log::GetLog()->info("[ZeroARKTrait] search hit after scanning {} actors in {} ms",
                                        s.scanned, (int)ms);
                    s.active = false;
                    SearchPkClear();   // traitfix8f（条二）：搜索结束 ⇒ 在途快照清空
                    return;
                }
            }

            //  第三轮（R-05 残余）：单 Tick 预算耗尽、而这份快照还没扫到尾 ⇒
            //   该玩家周围的 actor 数超过了每 Tick 预算，本单要拖到下一 Tick（甚至反复从头扫）。
            //   打一条 warn 带上玩家名与快照长度，便于排查"搜索慢/卡住"；一次搜索只报一条，防刷屏。
            if (budget == 0 && s.actor_cursor < s.actors.Num() && !s.budget_warned)
            {
                s.budget_warned = true;
                Log::GetLog()->warn("[ZeroARKTrait] search budget exhausted mid-snapshot: player={} snapshot_idx={} snapshot_actors={} budget/tick={} scanned_so_far={}",
                                    AsaApi::Tools::Utf8Encode(s.job.player), s.player_idx,
                                    s.actors.Num(), g_cfg.scan_budget, s.scanned);
            }

            if (s.actor_cursor >= s.actors.Num())
            {
                ++s.player_idx;
                s.actor_cursor = 0;
                s.actors = TArray<AActor*>();
            }

            // 进度回执（默认每 5 秒一条，写日志 + 发起者若有玩家则提示他）
            const unsigned long long now = GetTickCount64();
            if (now - s.last_report >= 5000)
            {
                s.last_report = now;
                const std::wstring prog = L"搜索进行中：已扫 " + std::to_wstring(s.scanned) +
                                          L" 只（玩家 " + std::to_wstring(s.player_idx + 1) + L"/" +
                                          std::to_wstring((int)s.locs.size()) + L"）";
                Log::GetLog()->info("[ZeroARKTrait] {}", AsaApi::Tools::Utf8Encode(prog));
                AShooterPlayerController* who = (s.job.targetGuardKind=="LEGACY" ? static_cast<AShooterPlayerController*>(s.job.buyerController.Get()) : FindPlayer(s.job.player));
                if (who != nullptr) SayRich(who, prog);
            }
        }
        // 预算用完：本 Tick 到此为止，下个 Tick 接着扫（进度记在 g_search 里）
    }

    // ---- v1.12.0 M4b 全局缓存（必须先声明：下面的函数要用）----
    //   线程修复（问题一）：g_shop_price_text 由命令回调线程（Trait 缓存价目）追加、
    //     Tick 线程（推送/算价载荷）读取 ⇒ 读写都要拿 g_price_mu；
    //   g_shop_push_last 会被回调线程、Tick、SpawnedPawnFor hook 三个地方写 ⇒ 改成原子量
    static std::wstring g_shop_price_text;    // 价目表全文（分块拼接）
    static std::mutex   g_price_mu;           // 只护 g_shop_price_text
    static std::atomic<bool>         g_shop_dirty{ false }; // 有新数据待下发
    static std::atomic<unsigned long long> g_shop_push_last{ 0 };   // 上次下发时刻（0=立刻推）

    // ---- v1.13.0 M4c：按玩家下发的点数表（机器人推"在线玩家余额"，键=角色名）----
    static std::map<std::wstring, int> g_player_points;
    // 按 EOS ID 存的点数表（比角色名可靠 —— ListPlayers 第二列就是它，push 时能直接拿到）
    static std::map<std::wstring, int> g_player_points_eos;
    // 本次服务器运行里"玩家 → buff 处理状态"（1=已摘旧 buff 待重挂 / 2=已处理）
    //   目的：每次玩家重新进来都摘掉旧 buff 再挂新的⇒ 客户端拿到刷新过的副本 ⇒ 不用重开游戏
    static std::map<std::wstring, int> g_join_state;
    // 每个玩家上一次推过去的载荷—— 数据没变就别再推
    //   原因：面板每次收到推送都会往控件里写（`||UI|` 那段）⇒ 会把玩家正在输入的搜索框内容刷掉
    static std::map<std::wstring, std::wstring> g_last_pushed;
static std::map<std::wstring, int> g_force_push_left;   // v1.20.9：新会话还要"无视去重"推几次（5 次 ≈ 10 秒就够面板接住）
    // g_force_push_left / g_last_pushed 会被命令回调线程(RCON/控制台) 与
    //   Tick 主线程同时读写 ⇒ 必须加锁（std::map 并发写 = 可能崩服）。
    //   用专用锁 g_push_mu；与 g_mu 同时持有时只允许 g_push_mu → g_mu。
    // 🔒 这把锁的声明已挪到文件开头（g_jobs 旁边）—— 下单预检也要用它，
    //   而预检在 EnqueueBuyReq 里（比这一行靠前）⇒ 只在开头留一处定义

static std::map<std::wstring, unsigned long long> g_reattach_until;   // v1.21.0：进服后"反复摘挂 buff"的窗口截止
static std::map<std::wstring, unsigned long long> g_reattach_last;    // v1.21.0：上次摘挂时刻
    static std::wstring g_shop_miss_name;   // "没查到点数"的日志对每个新名字只打一次，别每 2 秒刷屏

    // 命令：`Trait 缓存点数 <角色名> <点数>`（增量、可反复推）；`Trait 缓存点数 clear` 清空
    //  traitfix8b（2）：返回 false = 点数不是整数（调用方回明确错误，不再静默按 0 收下）
    bool CachePlayerPoints(const std::wstring& tail)
    {
        std::vector<std::wstring> tt;
        Split(Trim(tail), tt);
        if (tt.empty()) return false;
        if (tt[0] == L"clear" || tt[0] == L"清空")
        {
            size_t nName = 0, nEos = 0;
            {
                std::lock_guard<std::mutex> lk(g_push_mu);   // 线程修复：Tick 会读 ⇒ 加锁
                //  第三轮（R-11）：两张表必须一起清 —— 读余额（ShopDataForPlayer）先查 EOS 表、
                //   未命中才查名字表，只清名字表的话 EOS 表旧值仍会优先命中并下发 ⇒ clear 等于没生效。
                nName = g_player_points.size();
                nEos  = g_player_points_eos.size();
                g_player_points.clear();
                g_player_points_eos.clear();
            }
            Log::GetLog()->info("[ZeroARKTrait] player points tables cleared (byName={} byEos={})", nName, nEos);
            return true;
        }
        if (tt.size() < 2) return false;
        // 32 位十六进制 = EOS ID ⇒ 存进 EOS 表（按角色名匹配容易失手）
                // 角色名允许带空格 ⇒ 只有最后一段是参数（点数），其余合并成名字
        //   （EOS ID 无空格 ⇒ 行为与旧版完全一致）
        if (tt.size() >= 3 && tt[0] != L"clear" && tt[0] != L"清空")
        {
            std::wstring nm = tt[0];
            for (size_t i = 1; i + 1 < tt.size(); ++i) nm += L" " + tt[i];
            std::vector<std::wstring> nt;
            nt.push_back(nm);
            nt.push_back(tt.back());
            tt.swap(nt);
        }
        const bool isEos = (tt[0].size() == 32 &&
                            tt[0].find_first_not_of(L"0123456789abcdefABCDEF") == std::wstring::npos);
        //  traitfix8b（2）：点数整串校验（StrictInt 允许负号 ⇒ 正数加点/负数扣点的语义照旧）
        int n = 0;
        if (!StrictInt(tt[1], n))
        {
            Log::GetLog()->warn("[ZeroARKTrait] player points cache REFUSED: [{}] is not a whole number",
                                AsaApi::Tools::Utf8Encode(tt[1]));
            return false;
        }
        {
            std::lock_guard<std::mutex> lk(g_push_mu);   // 线程修复：两张点数表与 Tick 并发读写 ⇒ 加锁
            if (isEos) g_player_points_eos[tt[0]] = n;
            else       g_player_points[tt[0]] = n;
            Log::GetLog()->info("[ZeroARKTrait] player points updated ({}) byName={} byEos={}",
                                (isEos ? "eos" : "name"), g_player_points.size(), g_player_points_eos.size());
        }
        return true;
    }

    // ===== v1.16.0 自给自足的点数：本地点数文件 + 插件自己扣点 =====
    //   用户要求：「没有机器人扣点的方式也要做进配置」
    //   - points_mode=file  ⇒ 插件目录 ZeroARKTrait-points.txt（一行 `EOS=点数` 零第三方依赖）
    //   - charge_mode=plugin ⇒ 玩家下单时插件自己扣（db 走条件 UPDATE / file 改写本地文件）
    //   （g_charge_mode 的声明已提到上方）
    static std::map<std::wstring, int> g_file_points;  // EOS -> 点数（file 模式）
    static bool g_file_points_loaded = false;
    //  traitfix8b（4）：最近一次 LoadFilePoints 重读失败 ⇒ true（查点数回执据此如实报告"读文件失败"）
    static bool g_file_points_read_failed = false;
    // 线程修复（问题一）：这张表会被命令回调线程（查点数/设点数/买）与 Tick 线程（面板余额）
    //   同时 clear/读写 ⇒ 必须加锁。用递归锁 —— FilePointsAdd 内部还会调 LoadFilePoints/FilePointsOf
    static std::recursive_mutex g_fp_mu;

    //  文件才是 file 模式的唯一事实来源
    //   旧版只读一次（`g_file_points_loaded` 一置就不再读）⇒ 管理员手改
    //   `ZeroARKTrait-points.txt` 之后插件还在用内存里的旧值 （2026-09-28 验收实测：
    //   copy 回 3444 的备份后 `Trait 查点数` 还是 3393）
    //   ⇒ 现在每次取值都重读文件；`quiet=true` 时不打日志（避免每 2 秒刷屏）
    void LoadFilePoints(bool quiet)
    {
        std::lock_guard<std::recursive_mutex> lk(g_fp_mu);   // 线程修复：见 g_fp_mu
        g_file_points_loaded = true;
        //  traitfix8b（4）：分清"文件不在"与"读失败" —— 文件不在是首次运行的正常态（空表）；
        //   文件在却打不开/读到一半坏 ⇒ 保留旧表 + error 日志 + 置标记（回执里如实说"读文件失败"）。
        //   先读进临时表、全部成功才 swap —— 原来的 clear()+逐行灌 中途失败 = 半张表顶替全量
        //   （file 模式文件是唯一事实来源，少读 = 全员点数被少算）
        const std::string ptsPath = AsaApi::Tools::GetCurrentDir() +
                                    "/ArkApi/Plugins/ZeroARKTrait/ZeroARKTrait-points.txt";
        if (GetFileAttributesA(ptsPath.c_str()) == INVALID_FILE_ATTRIBUTES)
        {
            g_file_points.clear();
            g_file_points_read_failed = false;
            if (!quiet)
                Log::GetLog()->info("[ZeroARKTrait] file points: no file yet (0 entries)");
            return;
        }
        bool readOk = false;
        std::map<std::wstring, int> fresh;
        int badLines = 0;   // traitfix8c（4a）：单行值非法的计数（回执里如实 warn）
        readOk = LoadUtf8Kv(L"ZeroARKTrait-points.txt", [&fresh, &badLines](const std::wstring& k, const std::wstring& v) {
            if (k.empty()) return;
            //  traitfix8c（4a）：值必须【整串】是整数且在 int 范围内（StrictInt 现在带 ERANGE 检查）
            //   —— 手写的 "250oops" 不再被 _wtoi 静默截成 250。单行非法按保守策略拒绝该行
            //   （不进表）并计数 warn，不许静默变 0。
            int parsed = 0;
            if (!StrictInt(v, parsed))
            {
                ++badLines;
                return;
            }
            fresh[k] = parsed;
        });
        if (badLines > 0)
            Log::GetLog()->warn("[ZeroARKTrait] file points: {} value line(s) REJECTED (not a whole number / out of int range) - rows dropped",
                                badLines);
        if (readOk) g_file_points.swap(fresh);
        g_file_points_read_failed = !readOk;
        if (!readOk)
            Log::GetLog()->error("[ZeroARKTrait] file points READ FAILED - keeping previous in-memory table ({} entries)",
                                 g_file_points.size());
        else if (!quiet)
            Log::GetLog()->info("[ZeroARKTrait] file points loaded: {} entries", g_file_points.size());
    }

    // traitfix6（修复3）：保存必须【如实返回成败】—— 打不开、写失败、flush 后流不 good 都算失败。
    //   原来打开失败只 warn、写完不检查流状态 ⇒ file 模式可能没真正落盘却被当成"加点成功"，
    //   退款侧就会把没加上的点写成 REFUNDED（假报成功）。点数文件是 file 模式的唯一事实来源
    //   ⇒ 写不进去 = 没加点，必须让调用方知道。
    // traitfix7（修复1）：保存改成【可回退的替换】—— 原来用 ios::trunc 原地重写，磁盘满/
    //   写一半失败时点数文件本身已被截坏（返回 false 只说明"这次没成"，救不了文件）。
    //   现在照订单日志压实的同款配方：写 <file>.tmp → 原件改名 <file>.bak-<时间戳> →
    //   tmp 改名正式名 → 成功才删 .bak；任一步失败把 .bak 改回来并返回 false。
    //   一致性：LoadFilePoints/FilePointsOf 每次都重读文件当唯一事实来源，保存失败时内存里
    //   的脏值会在下次重读被文件内容覆盖（调用方都持 g_fp_mu ⇒ 改名窗口内无并发读）。
    //   已知边界（与订单压实同款）：原件改名与 tmp 改名之间进程崩溃 ⇒ 正式名暂缺但 .bak 在，
    //   人工把 .bak 改回正式名即可（Windows 两步改名没有原子 exchange，这是能做到的上限）。
    bool SaveFilePoints()
    {
        // 路径是纯 ASCII（D:\...\ArkApi\Plugins\ZeroARKTrait\...）⇒ 窄路径安全
        const std::string path = AsaApi::Tools::GetCurrentDir() +
                                 "/ArkApi/Plugins/ZeroARKTrait/ZeroARKTrait-points.txt";
        const std::string tmpPath = path + ".tmp";
        std::ofstream f(tmpPath.c_str(), std::ios::binary | std::ios::trunc);
        if (!f) { Log::GetLog()->warn("[ZeroARKTrait] file points SAVE FAILED (open tmp): {}", tmpPath); return false; }
        std::string out;
        for (std::map<std::wstring, int>::iterator it = g_file_points.begin(); it != g_file_points.end(); ++it)
            out += AsaApi::Tools::Utf8Encode(it->first) + "=" + std::to_string(it->second) + "\r\n";
        f.write(out.c_str(), (std::streamsize)out.size());
        f.flush();
        if (!f.good())   // 磁盘满/IO 故障在这里现形（原件未动，删掉半成品 tmp）
        {
            f.close();
            std::remove(tmpPath.c_str());
            Log::GetLog()->warn("[ZeroARKTrait] file points SAVE FAILED (write/flush, disk full?): {}", tmpPath);
            return false;
        }
        f.close();   // 关掉再改名（持有句柄时改名可能失败）
        SYSTEMTIME st;
        GetLocalTime(&st);
        char ts[32];
        sprintf_s(ts, "%04d%02d%02d-%02d%02d%02d",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        const std::string bakPath = path + ".bak-" + ts;
        const bool srcExists = GetFileAttributesA(path.c_str()) != INVALID_FILE_ATTRIBUTES;
        if (srcExists)
        {
            // ① 原件改名 .bak（内容仍在盘上）；失败 ⇒ 原件未动，删 tmp 返回 false
            if (std::rename(path.c_str(), bakPath.c_str()) != 0)
            {
                Log::GetLog()->warn("[ZeroARKTrait] file points SAVE FAILED (src->bak rename), original untouched, tmp removed: {}", path);
                std::remove(tmpPath.c_str());
                return false;
            }
        }
        // ② tmp 改名正式名；失败 ⇒ 把 .bak 改回来（原件恢复），回滚也失败则留 .bak 喊人
        if (std::rename(tmpPath.c_str(), path.c_str()) != 0)
        {
            if (srcExists && std::rename(bakPath.c_str(), path.c_str()) == 0)
                Log::GetLog()->warn("[ZeroARKTrait] file points SAVE FAILED (tmp->src rename), original RESTORED from .bak, tmp kept: {}", tmpPath);
            else if (srcExists)
                Log::GetLog()->warn("[ZeroARKTrait] file points SAVE FAILED and ROLLBACK FAILED - original content is in .bak: {}", bakPath);
            else
                Log::GetLog()->warn("[ZeroARKTrait] file points SAVE FAILED (tmp->src rename, no original file), tmp kept: {}", tmpPath);
            return false;
        }
        if (srcExists) std::remove(bakPath.c_str());   // ③ 全部成功才删 .bak（失败只留孤儿 .bak，src 已是新内容）
        return true;
    }

    //  traitfix8b（5）：保存配方"写 .tmp → 原件改名 .bak-<ts> → tmp 改名正式名"的两跳之间
    //   进程被杀 ⇒ 正式名暂缺、只剩 .bak-<ts>（traitfix7 已知边界：重启读到"文件不存在"＝空表，
    //   全员 0 点且无提示）。启动时恢复：正式名不存在而 .bak-* 存在 ⇒ 把最新的 .bak 改回正式名
    //   并记日志；正式名在 ⇒ 一个字节都不动（正常路径零开销）。
    //   时机：Plugin_Init 里、第一次 LoadFilePoints 之前调用。
    void RecoverFilePointsBak()
    {
        const std::string dir  = AsaApi::Tools::GetCurrentDir() + "/ArkApi/Plugins/ZeroARKTrait";
        const std::string path = dir + "/ZeroARKTrait-points.txt";
        if (GetFileAttributesA(path.c_str()) != INVALID_FILE_ATTRIBUTES) return;   // 正式名在 ⇒ 无事
        WIN32_FIND_DATAA fd;
        HANDLE h = FindFirstFileA((dir + "/ZeroARKTrait-points.txt.bak-*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) return;                                     // 没有 .bak ⇒ 首次运行
        std::string best = fd.cFileName;                    // bak-<时间戳> 字典序 = 时间序 ⇒ 取最大
        while (FindNextFileA(h, &fd))
            if (std::string(fd.cFileName) > best) best = fd.cFileName;
        FindClose(h);
        if (std::rename((dir + "/" + best).c_str(), path.c_str()) != 0)
            Log::GetLog()->error("[ZeroARKTrait] file points RECOVERY FAILED: {} -> ZeroARKTrait-points.txt"
                                 " (rename failed, manual fix needed)", best);
        else
            Log::GetLog()->warn("[ZeroARKTrait] file points RECOVERED from {}"
                                " (previous save was interrupted between the two renames)", best);
    }

    int FilePointsOf(const std::wstring& eos)
    {
        std::lock_guard<std::recursive_mutex> lk(g_fp_mu);   // 线程修复：见 g_fp_mu
        LoadFilePoints(true);   // 每次重读（文件是唯一事实来源）
        std::map<std::wstring, int>::iterator it = g_file_points.find(eos);
        return (it == g_file_points.end()) ? 0 : it->second;
    }

    //  traitfix8b（4）：最近一次重读点数文件是否失败 —— 调用方先取值（会触发重读）再问这个，
    //   失败时回执必须如实说"读文件失败"，不能拿旧表的数冒充当前余额
    bool FilePointsReadFailed()
    {
        std::lock_guard<std::recursive_mutex> lk(g_fp_mu);
        return g_file_points_read_failed;
    }

    bool FilePointsAdd(const std::wstring& eos, int delta, int* nowValue, bool* readFailedOut)
    {
        if (readFailedOut != nullptr) *readFailedOut = false;
        std::lock_guard<std::recursive_mutex> lk(g_fp_mu);   // 线程修复：见 g_fp_mu
        LoadFilePoints(true);   // 先重读再改（防覆盖别人手改的内容）
        //  traitfix8c（1）：重读失败 ⇒ 内存里是保留下来的【旧表】，拿它 ± delta 写回 =
        //   把旧余额覆盖到磁盘、丢掉没读到的别人的记录。立即中止、绝不 SaveFilePoints
        //   —— 磁盘文件一个字节不变；原因经 readFailedOut 如实回给调用方
        //   （回执要能看出"是读文件失败，不是点数不够/扣点失败"）。
        if (g_file_points_read_failed)
        {
            if (readFailedOut != nullptr) *readFailedOut = true;
            Log::GetLog()->error("[ZeroARKTrait] file points WRITE ABORTED (last read failed, file untouched): eos={} delta={}",
                                 AsaApi::Tools::Utf8Encode(eos), delta);
            return false;
        }
        //  直查内存表（不再经 FilePointsOf —— 那会再触发一次重读，万一这次重读又失败，
        //   上面刚判过的 read_failed 标记就被翻回旧值，等于白判；此处已在同一线程持锁内重读过）
        std::map<std::wstring, int>::iterator itF = g_file_points.find(eos);
        const int cur = (itF == g_file_points.end()) ? 0 : itF->second;
        //  traitfix-hardening2（②a）：用【宽整数】算 cur+delta —— 原来 `const int v = cur + delta`
        //   先算后判负，cur/delta 都接近 int 极值时是有符号溢出（UB，可能回绕成正数被写盘）。
        //   现在：宽整数求和，结果必须落在 0..INT_MAX，越界一律拒绝（不写盘、不改内存表）+ Warn。
        //   合法输入（结果落在 0..INT_MAX）行为与原来逐位一致。
        const long long vll = (long long)cur + (long long)delta;
        if (vll < 0 || vll > (long long)INT_MAX)
        {
            Log::GetLog()->warn("[ZeroARKTrait] file points out of range rejected: eos={} cur={} delta={} -> {} (allowed 0..{})",
                                AsaApi::Tools::Utf8Encode(eos), cur, delta, vll, INT_MAX);
            return false;
        }
        const int v = (int)vll;
        g_file_points[eos] = v;
        // traitfix6（修复3）：透传保存结果 —— 没真正落盘 = 没加点（内存里的新值会在下次
        //   LoadFilePoints 被文件内容覆盖，不留假象）。file 模式扣点（ChargePoints）与
        //   管理员改点命令同样受益：保存失败现在会被如实当成"操作没做成"。
        if (!SaveFilePoints()) return false;
        if (nowValue) *nowValue = v;
        return true;
    }

    // traitfix7（修复2）：透传保存结果 —— 原来 `if (n > 0) SaveFilePoints(); return n > 0;`
    //   忽略保存成败 ⇒ 保存失败时管理员命令假报 "OK: deleted"，下次 LoadFilePoints 该行复活。
    //   现在与 FilePointsAdd 同口径：没真正落盘 = 没删成（内存脏值会被下次重读的文件内容
    //   覆盖，不留假象）。saveFailedOut 区分"本来就没这行"（false）与"有这行但保存失败"（true），
    //   调用方据此回明确错误文案。
    bool FilePointsErase(const std::wstring& eos, bool* saveFailedOut, bool* readFailedOut)
    {
        if (saveFailedOut != nullptr) *saveFailedOut = false;
        if (readFailedOut != nullptr) *readFailedOut = false;
        std::lock_guard<std::recursive_mutex> lk(g_fp_mu);   // 线程修复：见 g_fp_mu
        LoadFilePoints(true);   // 先重读再删
        //  traitfix8c（1）：重读失败 ⇒ 绝不拿旧表删行后写盘（同 FilePointsAdd 的理由），
        //   磁盘文件一个字节不变，原因经 readFailedOut 如实上报。
        if (g_file_points_read_failed)
        {
            if (readFailedOut != nullptr) *readFailedOut = true;
            Log::GetLog()->error("[ZeroARKTrait] file points ERASE ABORTED (last read failed, file untouched): eos={}",
                                 AsaApi::Tools::Utf8Encode(eos));
            return false;
        }
        const size_t n = g_file_points.erase(eos);
        if (n == 0) return false;
        if (!SaveFilePoints())
        {
            if (saveFailedOut != nullptr) *saveFailedOut = true;
            return false;
        }
        return true;
    }

    //  唯一权威算价公式（面板显示 / 实际扣费 都用它 ⇒ 不会"看着打折、扣原价"）
    //   实付 = 基础价 × 层级系数(1 / 1.5 / 2) × 物种系数 × (1 - 权限组折扣/100)，四舍五入到整数
    int ComputePrice(const std::wstring& traitCn, int tier, const std::wstring& species, const std::wstring& eos)
    {
        // 真实扣费走带 30 秒缓存的组（够快）；查折扣那条命令走直查的组
        //   两条路都用下面这个同一份实现 ⇒ 不会出现"左边 0% 右边还按 10% 算"
        return ComputePriceWith(traitCn, tier, species, PermGroupsCached(eos));
    }

    //  发货失败必须退费—— charge_mode=plugin 是"先扣费、再把任务排队发货"，
    //   而发货可能被引擎拒绝（例如 `Adding this trait would exceed max stack limit`）、
    //   玩家掉线、或附近没有龙 ⇒ 这几种情况都得原样退回，否则就是白扣钱
    //   （2026-09-24 真机实测：一单成功、一单被引擎拒绝，两单都被扣了 204 点）
    bool RefundJobIfCharged(const Job& j, const std::wstring& reason)
    {
        if (g_charge_mode != L"plugin" || j.cost <= 0 || j.eos.empty()) return false;
        const std::wstring oid = j.order.empty() ? std::wstring(L"-") : j.order;
        //  traitfix-hardening2（①-2）：订单级幂等 —— 退款副作用【前】先读这单的最后已知状态：
        //    · 已 REFUNDED ⇒ 绝不重复退（从根上堵"重启重做"）：直接短路返回成功 + 一行 Info；
        //    · REFUNDING ⇒ 上一次退款"提交结果不明"未终态（或崩在退中点）⇒ 也不重复退，
        //      返回 false 让订单保持挂起交人工（与恢复扫描把 REFUNDING 归"不确定/人工"同口径）。
        //    这是比"只改状态"更硬的幂等：即便有别的路径再调本函数，也不会二次加点。
        if (!j.order.empty())
        {
            const std::wstring prev = OrdersLastKnownState(j.order);
            if (prev == L"REFUNDED")
            {
                Log::GetLog()->info("[ZeroARKTrait] refund SKIPPED (order already REFUNDED, idempotent): "
                                    "order={} eos={} amount={}",
                                    AsaApi::Tools::Utf8Encode(j.order), AsaApi::Tools::Utf8Encode(j.eos), j.cost);
                return true;   // 已退过 = 结局就是"已退"，对调用方报成功
            }
            if (prev == L"REFUNDING")
            {
                Log::GetLog()->warn("[ZeroARKTrait] refund SKIPPED (order in REFUNDING/uncertain, no auto-redo): "
                                    "order={} eos={} amount={}",
                                    AsaApi::Tools::Utf8Encode(j.order), AsaApi::Tools::Utf8Encode(j.eos), j.cost);
                AuditLog(L"退款跳过（订单处于 REFUNDING/结果不明，不自动重做）| 订单=" + j.order +
                         L" | eos=" + j.eos + L" | 金额=" + std::to_wstring(j.cost) + L" | 需人工核对");
                return false;  // 未终态 ⇒ 不算退成，保持挂起
            }
        }
        // traitfix5（修复1）：WAL —— 退款副作用【前】先落 REFUNDING 意图行。
        //   崩在"加点成功 ⇄ 写 REFUNDED"之间 ⇒ 重启看到 REFUNDING，不盲目重退（防重复加点），
        //   只审计喊人核对（选择理由见订单日志块顶部注释）。
        // traitfix6（修复2）：意图行落盘失败 ⇒【不加点，保持挂起】（不选"照做但打标记"的理由
        //   同发货侧注释：内存标记重启即丢、恢复流程看不见 ⇒ 不能作为安全依据）。
        //   此处点数确定没加成 ⇒ 退回 PENDING 保留"下次启动自动重试"语义；PENDING 也写不进去
        //   ⇒ 日志停在旧状态并审计喊人 —— 两条路都不会在"意图未落盘"时产生副作用。
        if (!j.order.empty() && !OrdersWriteState(j, L"REFUNDING", L"退款开始"))
        {
            OrdersNoteNoJournal(j.order);
            AuditLog(L"挂起订单意图行落盘失败，未加点 | 订单=" + j.order +
                     L" | 状态=REFUNDING | 副作用已拦下，保持挂起待重试或人工处理");
            if (!OrdersWriteState(j, L"PENDING", L"意图行落盘失败，未加点，保持挂起"))
                AuditLog(L"挂起订单状态行落盘失败 | 订单=" + j.order + L" | 想退回 PENDING 未成 | 需人工对账");
            return false;
        }
        int now = 0;
        bool rfReadFailed = false;   // traitfix8c（1）：读失败（文件未动）与写失败分开说清
        if (g_shop_points_mode == L"file")
        {
            if (!FilePointsAdd(j.eos, j.cost, &now, &rfReadFailed))
            {
                Log::GetLog()->error("[ZeroARKTrait] REFUND FAILED (file{}) order={} eos={} +{}",
                                     rfReadFailed ? ", READ FAILED - file untouched" : "",
                                     AsaApi::Tools::Utf8Encode(oid),
                                     AsaApi::Tools::Utf8Encode(j.eos), j.cost);
                // traitfix4（R-03）：退款失败 ⇒ 挂起记录保持 PENDING（仍在挂起），不许静默
                // traitfix6（修复3）：FilePointsAdd 现在如实反映持久化成败 ⇒ 走到这里就是
                //   "退款未落盘、点数没加成"，回退 PENDING 待重试是安全的
                //  traitfix8c（1）：读文件失败时点数文件一个字节没动，原因写进审计免得误判成磁盘坏
                if (!j.order.empty())
                    AuditLog(L"挂起订单仍在挂起 | 订单=" + j.order + L" | eos=" + j.eos +
                             L" | 金额=" + std::to_wstring(j.cost) +
                             L" | 退款未落盘(file)，点数没加成（确定未提交，可安全重试）" +
                             (rfReadFailed ? std::wstring(L"（读点数文件失败，文件未动）") : std::wstring(L"")) +
                             L" | 待重试或人工处理");
                // traitfix5（修复1）：退款没做成 ⇒ 把状态行退回 PENDING（否则日志停在 REFUNDING，
                //   重启会被当成"状态不确定"喊人，丢掉 traitfix4 既有的"下次启动自动重试"语义）。
                //   此处能退回的前提：file 加点已确认失败 ⇒ 点数确定没加成，重试是安全的。
                if (!j.order.empty() && !OrdersWriteState(j, L"PENDING", L"退款失败(file)退回挂起待重试"))
                    AuditLog(L"挂起订单状态行落盘失败 | 订单=" + j.order + L" | 想退回 PENDING 未成 | 需人工对账");
                return false;
            }
        }
        else if (g_shop_points_mode == L"db")
        {
            // v1.24.0：db 模式也要真退 —— 以前这里只报错就返回，
            //   等于玩家花了钱没拿到词条、点数还不退（得人工补）✗ 现在与 ChargePoints 对称 ✓
            //  traitfix-hardening2（①-1）：区分【三种结局】—— 旧注释断言"Exec 返回失败 ⇒ 点数确定没加成"
            //   【不成立】：UPDATE 可能已提交而 OK 响应丢失。只有"确定未提交"才退回 PENDING 自动重试；
            //   "提交结果不明"【绝不退回 PENDING】（退回 = 下次启动自动重做 = 可能重复加点），
            //   状态保持 REFUNDING（恢复扫描把它归入"不确定/人工"桶，不自动重做），只进人工核对。
            std::wstring rerr;
            RefundDbOutcome dbOut = RefundDbOutcome::UnknownCommit;
            if (!RefundPointsDb(j.eos, j.cost, &now, &rerr, &dbOut))
            {
                if (dbOut == RefundDbOutcome::UnknownCommit)
                {
                    //  结局②：提交结果不明 —— 已发出但没拿到（可解析的）应答。绝不退回 PENDING。
                    Log::GetLog()->error("[ZeroARKTrait] REFUND UNKNOWN (db, sent but no reply) order={} eos={} amount={} reason={} -> kept REFUNDING (manual)",
                                         AsaApi::Tools::Utf8Encode(oid), AsaApi::Tools::Utf8Encode(j.eos), j.cost,
                                         AsaApi::Tools::Utf8Encode(rerr));
                    if (!j.order.empty())
                    {
                        // 状态【保持/再写 REFUNDING】：语义明确为"结果不明、不自动重做"
                        if (!OrdersWriteState(j, L"REFUNDING", L"退款提交结果不明（已发出未获应答），不自动重做，需人工核对"))
                            AuditLog(L"挂起订单状态行落盘失败 | 订单=" + j.order +
                                     L" | 想写 REFUNDING(结果不明) 未成 | 需人工对账");
                        AuditLog(L"挂起订单退款提交结果不明 | 订单=" + j.order + L" | eos=" + j.eos +
                                 L" | 金额=" + std::to_wstring(j.cost) + L" | 原因=" + rerr +
                                 L" | 状态=REFUNDING（不自动重做）| 需人工核对（可能已退，勿重复退）");
                    }
                    return false;
                }
                //  结局③：确定未提交（连不上/命令没发出/服务器 ERR/影响 0 行）⇒ 退回 PENDING 待自动重试
                Log::GetLog()->error("[ZeroARKTrait] REFUND FAILED (db, not committed) order={} eos={} amount={} reason={}",
                                     AsaApi::Tools::Utf8Encode(oid), AsaApi::Tools::Utf8Encode(j.eos), j.cost,
                                     AsaApi::Tools::Utf8Encode(rerr));
                if (!j.order.empty())
                    AuditLog(L"挂起订单仍在挂起 | 订单=" + j.order + L" | eos=" + j.eos +
                             L" | 金额=" + std::to_wstring(j.cost) + L" | 退款未提交(db):" + rerr +
                             L" | 待重试或人工处理");
                if (!j.order.empty() && !OrdersWriteState(j, L"PENDING", L"退款未提交(db)退回挂起待重试"))
                    AuditLog(L"挂起订单状态行落盘失败 | 订单=" + j.order + L" | 想退回 PENDING 未成 | 需人工对账");
                return false;
            }
        }
        else
        {
            Log::GetLog()->error("[ZeroARKTrait] REFUND NEEDED but points_mode={} order={} +{} —— 需人工处理 ✗",
                                 AsaApi::Tools::Utf8Encode(g_shop_points_mode),
                                 AsaApi::Tools::Utf8Encode(oid), j.cost);
            // traitfix4（R-03）：模式不认 ⇒ 退款做不了 ⇒ 挂起记录保持 PENDING（仍在挂起）
            if (!j.order.empty())
                AuditLog(L"挂起订单仍在挂起 | 订单=" + j.order + L" | points_mode=" +
                         g_shop_points_mode + L" 不支持自动退款 | 需人工处理");
            // traitfix5（修复1）：同样退回 PENDING（模式不认 = 完全没碰点数 ⇒ 重试安全）
            if (!j.order.empty() && !OrdersWriteState(j, L"PENDING", L"退款失败(模式不认)退回挂起待重试"))
                AuditLog(L"挂起订单状态行落盘失败 | 订单=" + j.order + L" | 想退回 PENDING 未成 | 需人工对账");
            return false;
        }
        LedgerAppend(j.eos, L"TRAIT-REFUND " + oid, j.cost);      // v1.24.0：流水记一笔退回（正数）
        // traitfix4（R-03）②：退款成功 ⇒ 把挂起订单结成 REFUNDED（写清结局），并写"已退费"审计
        // traitfix5（修复6）：终态写失败要写审计"终态未落盘"；写成功且此前"无日志覆盖" ⇒ 解除标记（修复5）
        if (!j.order.empty())
        {
            if (!OrdersWriteState(j, L"REFUNDED", reason))
                AuditLog(L"挂起订单终态未落盘 | 订单=" + j.order + L" | 状态=REFUNDED | 需人工对账");
            else if (OrdersTakeNoJournal(j.order))
                AuditLog(L"订单此前无挂起记录（落盘失败），现退款终态已落盘 | 订单=" + j.order);
            AuditLog(L"挂起订单已退费 | 订单=" + j.order + L" | eos=" + j.eos +
                     L" | 退回=" + std::to_wstring(j.cost) + L" | 原因=" + reason);
        }
        AuditLog(L"插件退费 | 订单=" + oid + L" | eos=" + j.eos +
                 L" | 退回=" + std::to_wstring(j.cost) + L" | 余额=" + std::to_wstring(now) +
                 L" | 原因=" + reason);
        Log::GetLog()->warn("[ZeroARKTrait] refunded {} to {} (order={}, reason={}, mode={}) => now {}",
                            j.cost, AsaApi::Tools::Utf8Encode(j.eos),
                            AsaApi::Tools::Utf8Encode(oid),
                            AsaApi::Tools::Utf8Encode(reason),
                            AsaApi::Tools::Utf8Encode(g_shop_points_mode), now);
        return true;
    }

    // 按 DinoID 直接找那只龙（客户端面板下单用）
    //   一次购买只扫一遍，购买是低频事件 ⇒ 可以接受（原分片搜索是给反复查询用的）
    APrimalDinoCharacter* FindDinoById(unsigned int id1, unsigned int id2)
    {
        if (id1 == 0) return nullptr;
        UWorld* w = AsaApi::GetApiUtils().GetWorld();
        if (w == nullptr) return nullptr;
        TArray<AActor*> list;
        UGameplayStatics::GetAllActorsOfClass(w, APrimalDinoCharacter::StaticClass(), &list);
        for (int i = 0; i < list.Num(); ++i)
        {
            APrimalDinoCharacter* d = static_cast<APrimalDinoCharacter*>(list[i]);
            if (d == nullptr) continue;
            if (d->DinoID1Field() == id1 && d->DinoID2Field() == id2) return d;
        }
        return nullptr;
    }

    // 物种系数查表 —— 算价和推给面板的表都走它，保证"面板拿到的系数值"与"扣费用的系数值"
    //   来自同一张表（这部分是同源的）。
    //   ⚠ 但"同源"只到系数值为止：未列物种在这里兜底返回 1.0 ⇒ 面板仍会按 1.0 显示估价，
    //     而下单会被 SpeciesCoefHit 拒掉（use_species_default 默认 0）⇒ 显示与准入不一致。
    //     这是已知妥协：payload（||SPECIES|段）里没有"未配置"的表达方式，
    //     改面板 payload 会牵动客户端 mod —— 本轮不改，只在 SpeciesCoefHit 的注释里如实写明。
    //   规则：按蓝图路径（GetBlueprint）全串精确匹配（ASCII 忽略大小写），不再用子串 ContainsI；
    //   空蓝图串返回 0.0 / false（拒绝不传生物的旧 RCON 命令）。
    //   default 兜底只在 use_species_default=1 时生效；与 SpeciesCoefHit 同源。
    double SpeciesCoefOf(const std::wstring& species)
    {
        if (species.empty()) return 0.0;
        const auto it = g_shop_species_map.find(ToLowerAscii(Trim(species)));
        if (it != g_shop_species_map.end()) return it->second;
        if (g_species_use_default && g_shop_species_default >= 0.0) return g_shop_species_default;   // default 兜底（开关=1 才生效）
        return 1.0;
    }

    //  物种是否【真的在系数表里】（按完整蓝图路径精确命中；未命中 = 拒绝）
    //   空串一律返回 false（拒绝不传生物的 RCON 下单，即使开启 use_species_default）。
    bool SpeciesCoefHit(const std::wstring& species)
    {
        if (species.empty()) return false;
        const auto it = g_shop_species_map.find(ToLowerAscii(Trim(species)));
        if (it != g_shop_species_map.end()) return true;
        return (g_species_use_default && g_shop_species_default >= 0.0);
    }

    // 推给面板的"键"要消毒 —— 龙名/物种名里若混进 `|` 或 `=` 会把
    //   整个载荷的分段结构搞坏（玩家的自定龙名可以随便打）
    std::wstring SanitizeShopKey(const std::wstring& s)
    {
        std::wstring o;
        for (size_t i = 0; i < s.size() && o.size() < 40; ++i)
        {
            const wchar_t c = s[i];
            if (c == L'|' || c == L'=' || c == L'\r' || c == L'\n' || c == L'\t') continue;
            o.push_back(c);
        }
        while (!o.empty() && o[0] == L' ') o.erase(o.begin());
        while (!o.empty() && o.back() == L' ') o.pop_back();
        return o;
    }

    int ComputePriceWith(const std::wstring& traitCn, int tier, const std::wstring& species,
                         const std::vector<std::wstring>& groups)
    {
        //  价格表的键可能是中文（用户 ini 里就是 `嗜血=800`），而"下单"那条路
        //   传进来的是内部英文名Vampiric ⇒ 直接 _wcsicmp 永远比不中 ⇒ 误报"这个词条还没定价"
        //   （面板显示那条路本来就走 LangNameOf ⇒ 所以"面板有价、下单说没定价"这种鬼现象）
        //   ⇒ 两边都先过 NormalizeTraitName 归一化成内部英文名再比
        const std::wstring wantEn = NormalizeTraitName(traitCn);
        float base = -1.0f;
        for (size_t i = 0; i < g_shop_price_table.size(); ++i)
            if (_wcsicmp(g_shop_price_table[i].first.c_str(), traitCn.c_str()) == 0 ||
                _wcsicmp(NormalizeTraitName(g_shop_price_table[i].first).c_str(), wantEn.c_str()) == 0)
            { base = g_shop_price_table[i].second; break; }
        if (base < 0.0f) return -1;                       // 没定价 ⇒ 交给调用方按失败处理
        const int ti = (tier < 0) ? 0 : ((tier > 2) ? 2 : tier);
        //  物种没写系数 ⇒ -2（与"词条没定价"的 -1 区分开），由调用方给出对应提示并拒绝
        if (!SpeciesCoefHit(species)) return -2;
        const double sp = SpeciesCoefOf(species);
        const float disc = DiscountFor(groups);
        // 报价和购买共用此计算；旧面板自行算价时兼容性须实机核验。保留既有先取整规则。
        //  traitfix8h（2）：浮点转 int 之前先验界 —— C++ 里浮点转 int 超出 int 可表示范围
        //   是未定义行为（可能得到任意值 ⇒ 乱扣钱/负价），所以两次窄化前都检查
        //   isfinite、>=0、<= INT32_MAX；不满足 ⇒ 拒绝这笔订单并写审计行（价格越界）。
        //   检查值用 double 比（(float)INT32_MAX = 2147483648.0f，恰为该值的浮点会被
        //   double 比较精确拦下），算式本身一个字没动 ⇒ 未越界时结果与原来逐位一致。
        const float unitF = base * (1.0f - disc / 100.0f) + 0.5f;
        if (!std::isfinite(unitF) || unitF < 0.0f || (double)unitF > (double)INT32_MAX)
        {
            AuditLog(L"下单拒绝（价格越界） | 词条=" + traitCn + L"[" + std::to_wstring(tier) +
                     L"] | 物种=" + species + L" | 折后单价超界，本单拒绝");
            return -1;
        }
        const int unit = (int)unitF;
        float p = (float)unit * g_shop_tier_coef[ti] * (float)sp;
        //  修复（R-09）：负价绝不许钳成 0 —— 钳 0 = 免费发货。
        //   系数已在上游校验为正数，这里仍出负价只可能是折扣/基础价被配坏 ⇒ 按"没定价"拒绝。
        //  第三轮（R-09 残余）：p == 0 同样按"没定价"拒绝（返回 -1）——
        //   极小正系数 × 小整数单价 / 取整都可能把实付凑成 0，而 ChargePoints 与
        //   PluginChargeInTick 对 cost<=0 直接放行 ⇒ 0 价 = 免费发货。
        //   绝不允许取整成 0 ⇒ 免费；价表载入已拒 ≤0 的基础价，这里是最后一道闸
        //   （那两处 cost<=0 的放行分支保留不动，当不可达路径的安全网）。
        if (p <= 0.0f) return -1;
        //  第三轮复查补（R-09 的最后一条余路）：正数也可能被四舍五入成 0
        //   （例：50 × 0.75 × 0.0001 = 0.00375 ⇒ (int)(p + 0.5f) = 0）
        //   ⇒ 取整后必须再判一次：0 价会被 ChargePoints / PluginChargeInTick 的
        //     cost<=0 分支放行 ⇒ 0 价就等于免费发货。这里一律按"没定价"拒绝。
        //  traitfix8h（2）：取整（第二处浮点转 int）前同样先验界。
        const float pR = p + 0.5f;
        if (!std::isfinite(pR) || pR < 0.0f || (double)pR > (double)INT32_MAX)
        {
            AuditLog(L"下单拒绝（价格越界） | 词条=" + traitCn + L"[" + std::to_wstring(tier) +
                     L"] | 物种=" + species + L" | 实付价超界，本单拒绝");
            return -1;
        }
        const int rounded = (int)pR;
        if (rounded <= 0) return -1;
        return rounded;
    }

    // 扣点（charge_mode=plugin）：db 用条件 UPDATE⇒ 绝不可能扣成负数；file 改写本地文件
    //  traitfix-chargesym（P0-1）：新增结局出参，把"失败"细分成 确定未提交 / 提交不明 ——
    //   与退款侧 RefundPointsDb 完全同口径（复用同一个 RefundDbOutcome + 同一个
    //   DbErrMeansNotCommitted，判定只此一处，不在扣费侧重写一份）。
    //  traitfix-chargesym2（残留①）：两处收紧，方向与退款侧一致 ——
    //   ① `outcome` 是【必传】的（原声明带 =nullptr 默认 ⇒ 将来漏传一次就又把 UnknownCommit
    //      丢掉、退回静默丢点；去掉默认后漏传直接编译不过，见报告负例①）；
    //   ② 初值取【保守值 UnknownCommit】（原来是 NotCommitted="确定没扣"，等于"新写的分支
    //      忘了降级就放过"）：入口先按"提交不明"挂起待确认，只有【确定没碰数据库/确定没写成】
    //      的出口（参数没发、没连上、SELECT 没成功、余额不足、影响 0 行、file 路径各出口）
    //      才显式降级成 NotCommitted；UPDATE 已发出但应答丢失才是 UnknownCommit。
    //   ⇒ 任何将来新增的提前返回，默认归宿都是"挂起待人工"，不是"静默丢点"。
    bool ChargePoints(const std::wstring& eos, int cost, std::wstring* err, RefundDbOutcome* outcome)
    {
        *outcome = RefundDbOutcome::UnknownCommit;   // 保守默认：漏判的分支一律交人工
        if (cost <= 0) { *outcome = RefundDbOutcome::Ok; return true; }   // 不用扣 = 没有扣点这回事
        if (eos.empty())   // 参数问题：SQL 根本没发
        {
            *outcome = RefundDbOutcome::NotCommitted;
            if (err) *err = L"读不到你的 EOS ID";
            return false;
        }

        if (g_shop_points_mode == L"file")
        {
            //  file 模式【完全不碰数据库】：所有出口都是"确定未提交"或"确定已写成"，
            //   逐条显式降级 —— 保守默认只留给 db 那条真的说不清的路。
            //  traitfix8c（1）→ traitfix8d（1）：不许拿【历史失败标记】在重读前短路 ——
            //   原来入口先判 FilePointsReadFailed()，前一笔遇读失败、文件恢复后，这个旧 true
            //   会把后续买单持续挡住（买单自己没有触发重读的机会，要等别的路径来清）。
            //   现在先执行一次会重读的 FilePointsOf()（内部 LoadFilePoints 成功即刷新标记），
            //   再按【这一次读取】的结果判断：刚失败 ⇒ 如实回"读点数文件失败"且后面绝不写盘。
            *outcome = RefundDbOutcome::NotCommitted;
            const int cur = FilePointsOf(eos);
            if (FilePointsReadFailed()) { if (err) *err = L"读点数文件失败"; return false; }
            if (cur < cost) { if (err) *err = L"点数不足"; return false; }
            int now = 0;
            bool readFailed = false;
            if (!FilePointsAdd(eos, -cost, &now, &readFailed))
            {
                if (err) *err = readFailed ? L"读点数文件失败" : L"扣点失败";
                return false;
            }
            Log::GetLog()->info("[ZeroARKTrait] charge(file) eos={} -{} => {}",
                                AsaApi::Tools::Utf8Encode(eos), cost, now);
            *outcome = RefundDbOutcome::Ok;
            return true;
        }

        // db 模式
        if (!DbBackoffOpen())                  // 线程修复：退避期内直接按"连不上"处理
        {
            *outcome = RefundDbOutcome::NotCommitted;
            if (err) *err = L"数据库连不上";
            return false;
        }
        minimysql::Conn c;
        std::string e;
        if (!c.Open(Narrow(g_db_host), g_db_port, Narrow(g_db_user), Narrow(g_db_pass), Narrow(g_db_name), e))
        {
            DbBackoffMark();
            *outcome = RefundDbOutcome::NotCommitted;   // 没连上 = SQL 没发
            if (err) *err = L"数据库连不上";
            Log::GetLog()->warn("[ZeroARKTrait] charge db connect failed: {}", e);
            return false;
        }
        const std::string tbl = Narrow(g_db_table), kcol = Narrow(g_db_key), vcol = Narrow(g_db_val);
        //  traitfix-chargesym（P2-1）：EOS 字面量改走 SqlLit —— 与退款（RefundPointsDb 内
        //   同一句 SqlLit(eos, 50)）、流水（LedgerAppend）同一口径，转义 ' 与 \、丢控制字符、按宽字符截断。
        const std::string key = SqlLit(eos, 50);
        std::string val;
        if (!c.QueryOne("SELECT " + vcol + " FROM " + tbl + " WHERE " + kcol + " = " + key, val, e))
        {
            *outcome = RefundDbOutcome::NotCommitted;   // UPDATE 还没发出 ⇒ 确定没扣
            if (err) *err = L"查点数失败";
            Log::GetLog()->warn("[ZeroARKTrait] charge db query failed: {}", e);
            return false;
        }
        //  traitfix-chargesym（P2-5）→ traitfix-chargesym2（残留③）：余额读数走共用解析
        //   ParseBalanceInt（strtoll + ERANGE + 0..INT_MAX 闸，全文件只此一份口径）——
        //   解析不出合法值时按"读不到余额"拒单（真正扣点仍靠条件 UPDATE + affected==1 兜底）。
        int have = 0;
        if (!ParseBalanceInt(val, &have))
        {
            *outcome = RefundDbOutcome::NotCommitted;   // UPDATE 还没发出 ⇒ 确定没扣
            if (err) *err = L"查点数失败（余额值异常）";
            Log::GetLog()->warn("[ZeroARKTrait] charge db bad balance value eos={} raw={}",
                                AsaApi::Tools::Utf8Encode(eos), val);
            return false;
        }
        if (have < cost)   // UPDATE 还没发出 ⇒ 确定没扣
        {
            *outcome = RefundDbOutcome::NotCommitted;
            if (err) *err = L"点数不足（现有 " + std::to_wstring(have) + L"）";
            return false;
        }
        const std::string sql = "UPDATE " + tbl + " SET " + vcol + " = " + vcol + " - " + std::to_string(cost) +
                                " WHERE " + kcol + " = " + key + " AND " + vcol + " >= " + std::to_string(cost);
        //  修复（R-01③）：不能再只看"SQL 没报错" —— 条件 UPDATE 必须确认 affected rows
        //   恰好为 1 才算真的扣到了；为 0 说明余额不足或被并发改动 ⇒ 绝不许发货
        unsigned long long affected = 0;
        if (!c.Exec(sql, affected, e))
        {
            //  traitfix-chargesym（P0-1）：Exec==false 不等于"没提交" —— OK 包可能在套接字上丢了，
            //   UPDATE 已经生效。只有"确定未提交"才降级成 NotCommitted（调用方放预占+失败回执是安全的）；
            //   其余（超时/空响应/坏 OK 包）留在入口那个保守的 UnknownCommit，由调用方落订单号 + 待确认态，
            //   绝不当失败放过（放过 = 玩家点数被扣走却不发货、恢复扫描找不到 = 静默丢点）。
            //  traitfix-chargesym2（残留①）：这里从"默认升级"改成"确定未提交才降级" ——
            //   方向换了，结局一样，但缺省归宿从"放过"变成了"挂起待确认"。
            if (DbErrMeansNotCommitted(e)) *outcome = RefundDbOutcome::NotCommitted;
            if (err) *err = L"扣点失败";
            Log::GetLog()->warn("[ZeroARKTrait] charge db update failed: {}", e);
            return false;
        }
        if (affected != 1)
        {
            *outcome = UiDbAffected::Classify(affected) == UiDbAffected::Kind::Zero
                ? RefundDbOutcome::NotCommitted : RefundDbOutcome::UnknownCommit; // >1 rows may have changed.
            if (err) *err = L"扣点未生效（余额不足或余额刚被并发改动，现有 " + std::to_wstring(have) + L"）";
            Log::GetLog()->warn("[ZeroARKTrait] charge db affected={} (expected 1; zero=not-committed, multiple=UNKNOWN REVIEW) eos={} -{}",
                                affected, AsaApi::Tools::Utf8Encode(eos), cost);
            return false;
        }
        //  修复（R-10）：扣点成功后把该玩家的 db 点数缓存失效，
        //   否则 TTL 内面板还会拿扣费前的旧余额
        { std::lock_guard<std::mutex> lock(g_db_mu); g_db_points_cache.erase(eos); }
        *outcome = RefundDbOutcome::Ok;
        Log::GetLog()->info("[ZeroARKTrait] charge(db) eos={} -{} (had {})",
                            AsaApi::Tools::Utf8Encode(eos), cost, have);
        return true;
    }

    // ============ traitfix8i（2026-10-07）：面板价目生成路径的浮点转整型验界 ============
    //   与 traitfix8h 给扣费路径（ComputePriceWith）装的闸同一口径，这次补面板那两处姊妹点。
    //   为什么必要：下发给面板的价目串有两个来源 ——
    //     ① 插件自读价表（LoadShopPriceTable 已限有限正数且 ≤1e9）；
    //     ② 外部经 RCON `Trait 缓存价目` 推来的 g_shop_price_text —— 这一路是全文件里唯一
    //        没有经过任何数值校验就进入算价的价格源（可推任意文本 / 极大值 / inf）。
    //   C++ 里浮点转 int 若超出 int 可表示范围就是未定义行为（实测可能得到 INT_MIN 之类的任意
    //   值）⇒ 面板会显示一个和实际扣费无关的数。强转前先验 isfinite 且落在 [0, INT32_MAX]。
    //   对照口径用 double 比（(float)INT32_MAX 会舍入成 2147483648.0f，float 比会把恰好等于
    //   该值的浮点放过去）；合法值走原表达式一字未动 ⇒ 输出逐位不变。
    bool PriceIntFit(double x)
    {
        return std::isfinite(x) && x >= 0.0 && x <= (double)INT32_MAX;
    }

    //   刷屏抑制（2026-10-07 服主定「日志干净点好」）：这两段对每个玩家、每次周期推送都会跑
    //   （push_seconds 默认几秒一次）⇒ 改成【按路径限速：同一条路径每秒最多一条 Warn】。
    //   原先是"按 路径+词条名+原值 去重、进程内只记一条、集合封顶 512" ⇒ 一批坏值会一次刷出
    //   几十条（同一路径上 50 个词条就是 50 条）。限速后日志量有硬上界（每条路径 ≤1 条/秒），
    //   而且状态表的键只有路径本身（内部固定字符串）⇒ 不随外部输入增长、不需要封顶。
    //   回退 0 的行为与告警内容一字未变。
    static std::mutex g_price_bound_mu;
    static std::map<std::wstring, unsigned long long> g_price_bound_last;
    //   被限速压掉的条数（按路径计）：下次真正写出日志时把它一起报出来 ——
    //   这样"日志干净"与"归因完整"两件事都保住（2026-10-07 补，服主「该补就补」）。
    static std::map<std::wstring, long long> g_price_bound_suppressed;
    void WarnPriceBoundOnce(const std::wstring& route, const std::wstring& traitName, const std::wstring& rawTok)
    {
        long long swallowed = 0;
        {
            std::lock_guard<std::mutex> lk(g_price_bound_mu);
            const unsigned long long now = GetTickCount64();
            ++g_price_bound_suppressed[route];
            std::map<std::wstring, unsigned long long>::iterator it = g_price_bound_last.find(route);
            if (it != g_price_bound_last.end() && (now - it->second) < 1000ULL) return;
            g_price_bound_last[route] = now;
            swallowed = g_price_bound_suppressed[route] - 1;   // 除本条之外、自上次输出后被压掉的
            g_price_bound_suppressed[route] = 0;
        }
        Log::GetLog()->warn("[ZeroARKTrait] shop price out of int range ({} -> this cell pushed as 0): "
                            "trait=[{}] raw=[{}] suppressed_since_last={}",
                            AsaApi::Tools::Utf8Encode(route), AsaApi::Tools::Utf8Encode(traitName),
                            AsaApi::Tools::Utf8Encode(rawTok), swallowed);
    }

    // ============ 价格同源收口（2026-10-07）：外部推来的价 vs 内置价表 ============
    //   服主口径：「价格都是插件推给 mod 面板的」＋「机器人早就不参与词条商店了」。
    //     面板价 = 插件推出去的价（`POINTS|…` 价目串 + `||PRICES3|` 预计算的各级价）
    //     实扣价 = 内置价表 g_shop_price_table（ComputePriceWith 只查它）
    //   旧行为：外部经 RCON `Trait 缓存价目` 推来的 g_shop_price_text 一旦非空就【无条件优先】
    //     ⇒ 只要有人推过与内置表不同的价，就会出现"面板显示 A、实扣 B"
    //       （_final_review_gpt6sol.md 第 2 节第 5 条）。
    //   现在：只有 ① 内置价表不可用（空），或 ② 外部文本与内置表【逐条一致】时才采纳外部；
    //     不一致就忽略外部、改用内置表，并写一条 Warn（条数 + 首个不一致的词条名）。
    //
    //   比对口径（只在正文首段 `POINTS|…` 上做；插件自己追加的 `||SPECIES/||TIERS/||PRICES3`
    //   段不参与，外部正文里即便带了也不比）：
    //     - 外部条目：索引 >=2，偶数=名、奇数=价
    //     - 名字两侧都过 NormalizeTraitName 再 _wcsicmp（中英名/内部英文名都能对上）
    //     - 价格两侧都按整串解析成 double，必须完全相等
    //     - 集合也要一致：缺条、多一条、名价不成对、格式不对都算不一致
    //   返回不一致的条数（0 = 完全一致 ⇒ 外部那份可采纳）；firstName 写首个不一致的词条名。
    //   名字比对：两侧都归一化成内部英文名再忽略大小写比
    //     （价格表的键通常是中文，外部推来的可能是英文内部名 —— 直接比永远不中）
    bool TraitNameSame(const std::wstring& a, const std::wstring& b)
    {
        return _wcsicmp(NormalizeTraitName(a).c_str(), NormalizeTraitName(b).c_str()) == 0;
    }
    int ExternalPriceDiffCount(const std::wstring& ext, std::wstring* firstName)
    {
        if (firstName != nullptr) firstName->clear();

        //  `||` 之后是插件自己追加的段（SPECIES/TIERS/PRICES3），不参与比对
        std::wstring head = ext;
        const size_t dd = head.find(L"||");
        if (dd != std::wstring::npos) head = head.substr(0, dd);

        std::vector<std::wstring> toks;
        {
            size_t pos = 0;
            for (;;)
            {
                const size_t b = head.find(L'|', pos);
                toks.push_back((b == std::wstring::npos) ? head.substr(pos) : head.substr(pos, b - pos));
                if (b == std::wstring::npos) break;
                pos = b + 1;
            }
        }
        // 结构必须是 `POINTS|<余额>|名|价|…`（否则整份判为不可采纳）
        if (toks.size() < 2 || toks[0] != L"POINTS")
        {
            if (firstName != nullptr) *firstName = L"(格式不是 POINTS|…)";
            return 1;
        }
        // 名/价必须成对（toks[0]=POINTS、toks[1]=余额，之后必须是偶数个）
        if ((toks.size() - 2) % 2 != 0)
        {
            if (firstName != nullptr) *firstName = L"(名价不成对)";
            return 1;
        }

        std::vector<std::pair<std::wstring, std::wstring> > extItems;   // (名原文, 价原文)
        for (size_t i = 2; i + 1 < toks.size(); i += 2)
            extItems.push_back(std::make_pair(toks[i], toks[i + 1]));

        // 价格同源（2026-10-07 收口）：外部若含【同名重复】词条（可能一条正确一条错误），
        //   下面逐条"能在外部找到同名同价"的判据会因那条正确的巧合而放行 ⇒ 这里先做重复检测：
        //   一旦出现同名重复即判为不一致（丢弃外部、回落内置 + Warn），不猜哪条为准。
        for (size_t a = 0; a + 1 < extItems.size(); ++a)
        {
            for (size_t b = a + 1; b < extItems.size(); ++b)
            {
                if (TraitNameSame(extItems[a].first, extItems[b].first))
                {
                    if (firstName != nullptr && firstName->empty()) *firstName = extItems[a].first;
                    return 1;   // 非 0 = 不采纳外部
                }
            }
        }

        int diff = 0;
        // 逐条内置表：必须能在外部找到"同名同价"的条目
        for (size_t i = 0; i < g_shop_price_table.size(); ++i)
        {
            const std::wstring shown = LangNameOf(g_shop_price_table[i].first);
            bool ok = false;
            for (size_t j = 0; j < extItems.size(); ++j)
            {
                if (!TraitNameSame(extItems[j].first, shown)) continue;
                double ev = 0.0;
                if (StrictFloat(extItems[j].second, ev) && ev == g_shop_price_table[i].second) { ok = true; break; }
            }
            if (!ok)
            {
                ++diff;
                if (firstName != nullptr && firstName->empty()) *firstName = shown;
            }
        }
        // 外部多出来的条目（内置表里没有同名）也算不一致
        for (size_t j = 0; j < extItems.size(); ++j)
        {
            bool found = false;
            for (size_t i = 0; i < g_shop_price_table.size(); ++i)
                if (TraitNameSame(extItems[j].first, LangNameOf(g_shop_price_table[i].first))) { found = true; break; }
            if (!found)
            {
                ++diff;
                if (firstName != nullptr && firstName->empty()) *firstName = extItems[j].first;
            }
        }
        return diff;
    }

    //   这条 Warn 在 ShopDataForPlayer（每个玩家、每个推送周期）里都会走到 ⇒ 加去重：
    //   只有"不一致的形态"（条数 / 首个不一致名 / 外部正文长度）变了才再写一条，
    //   免得默认几秒一次的周期推送把日志刷爆。（不动既有的 WarnPriceBoundOnce 限速设施 —— 红线）
    static std::mutex   g_price_same_mu;
    static std::wstring g_price_same_last_key;
    void WarnExternalPriceMismatchOnce(int diffN, const std::wstring& firstName, size_t extLen)
    {
        const std::wstring key = std::to_wstring(diffN) + L"|" + firstName + L"|" + std::to_wstring(extLen);
        {
            std::lock_guard<std::mutex> lk(g_price_same_mu);
            if (key == g_price_same_last_key) return;
            g_price_same_last_key = key;
        }
        Log::GetLog()->warn("[ZeroARKTrait] 外部价目与内置表不一致，已忽略（改用内置价表）: diff={} first=[{}] extLen={}",
                            diffN, AsaApi::Tools::Utf8Encode(firstName), extLen);
    }

    // 把价目串开头 `POINTS|<点数>|` 里的点数换成该玩家的余额（找不到就填 0）
    //    只做 FString ← std::wstring 这一向的转换（全文件都是这个方向，安全）
    std::wstring ShopDataForPlayer(const FString& player, const std::wstring& eosId = L"",
                                   AShooterPlayerController* pcForAlias = nullptr)
    {
        // 外部没推价目时 ⇒ 用插件自己读到的价目表（让插件自给自足）
        std::wstring base;
        { std::lock_guard<std::mutex> lk(g_price_mu); base = g_shop_price_text; }   // 线程修复：加锁取价目
        //  价格同源收口（2026-10-07）：外部推来的价【不再无条件优先】——
        //   只有 ① 内置价表不可用（空），或 ② 外部文本与内置表逐条一致时才采纳外部；
        //   不一致就忽略外部、改用内置表，并写一条 Warn（条数 + 首个不一致的词条名）。
        //   这样"面板显示 A、实扣 B"这一路被堵死：面板价与实扣价同源（都是内置表）。
        if (!base.empty() && !g_shop_price_table.empty())
        {
            std::wstring firstDiff;
            const int diffN = ExternalPriceDiffCount(base, &firstDiff);
            if (diffN != 0)
            {
                WarnExternalPriceMismatchOnce(diffN, firstDiff, base.size());
                base.clear();   // 忽略外部 ⇒ 下面回落到内置表
            }
        }
        if (base.empty()) base = BuildShopDataFromOwnTable();
        if (base.compare(0, 7, L"POINTS|") != 0) return base;
        const size_t bar = base.find(L'|', 7);
        if (bar == std::wstring::npos) return base;

        int pts = 0;
        bool got = false;
        // points_mode=file ⇒ 用插件目录里的本地点数文件（零依赖 一行 `EOS=点数`）
        if (g_shop_points_mode == L"file" && !eosId.empty())
        {
            pts = FilePointsOf(eosId);
            got = true;
        }
        // points_mode=db ⇒ 插件自己读数据库（按 EOS ID，带缓存与超时）
        if (!got && g_shop_points_mode == L"db" && !eosId.empty())
        {
            got = FetchPointsFromDb(eosId, pts);
            if (!got) Log::GetLog()->warn("[ZeroARKTrait] db points failed for {}, falling back to push table", AsaApi::Tools::Utf8Encode(eosId));
        }
        // push 模式（默认），或 db 读失败时降级
        if (!got)
        {
            pts = 0;
            // 先按 EOS ID 查（最可靠），查不到再按角色名逐个比
            //   线程修复：两张点数表会被回调线程（Trait 缓存点数）写 ⇒ 读取要拿 g_push_mu
            std::lock_guard<std::mutex> lk(g_push_mu);
            if (!eosId.empty())
            {
                std::map<std::wstring, int>::const_iterator ie = g_player_points_eos.find(eosId);
                if (ie != g_player_points_eos.end()) { pts = ie->second; got = true; }
            }
            if (!got)
            {
                for (std::map<std::wstring, int>::const_iterator it = g_player_points.begin(); it != g_player_points.end(); ++it)
                {
                    const FString key(it->first.c_str());
                    if (key == player) { pts = it->second; got = true; break; }
                }
            }
            if (!got)
            {
                // 诊断：把插件眼里"玩家的名字 / EOS / 两张表的条数"打出来（每个新名字只报一次）
                const std::wstring wn(*player);
                if (wn != g_shop_miss_name)
                {
                    g_shop_miss_name = wn;
                    Log::GetLog()->warn("[ZeroARKTrait] points NOT found: name=[{}] eos=[{}] byName={} byEos={}",
                                        AsaApi::Tools::Utf8Encode(wn), AsaApi::Tools::Utf8Encode(eosId),
                                        g_player_points.size(), g_player_points_eos.size());
                }
            }
        }
        std::wstring out = base.substr(0, 7) + std::to_wstring(pts) + base.substr(bar);

        // 按这个玩家的权限组打折 —— 面板显示的就是折后价
        //   out 结构: POINTS|<余额>|名|价|名|价|…  ⇒ 索引 0/1 原样，之后偶数=名、奇数=价
        //   取整用 floor(p*k+0.5) —— 和后面"实际扣费"必须用同一个公式
        {
            const float disc = DiscountFor(PermGroupsCached(eosId));
            if (disc > 0.0f)
            {
                const float k = 1.0f - disc / 100.0f;
                std::wstring rebuilt;
                size_t pos = 0; int idx = 0;
                std::wstring nameTok;                 // traitfix8i：只给越界 Warn 当词条名用（上一格就是名）
                for (;;)
                {
                    const size_t bar2 = out.find(L'|', pos);
                    const std::wstring tok = (bar2 == std::wstring::npos) ? out.substr(pos) : out.substr(pos, bar2 - pos);
                    if (idx == 0)      rebuilt = tok;
                    else if (idx == 1) rebuilt += L"|" + tok;
                    else if (idx % 2 == 0) { rebuilt += L"|" + tok; nameTok = tok; }                 // 词条名
                    else
                    {
                        const float p = (float)_wtof(tok.c_str());
                        wchar_t pbuf[32];
                        //  traitfix8i（1）：折后价 = p*k+0.5 转 int 前验界（p 可能来自外部推的价目串）。
                        //   越界 ⇒ 该格输出整数 0（绝不让 UB 决定显示什么），并写明"折扣回写"这一路的 Warn。
                        //   合法值仍走原来那个表达式 ⇒ 逐位不变。
                        const double dv = (double)(p * k + 0.5f);
                        if (!PriceIntFit(dv))
                        {
                            swprintf_s(pbuf, L"%d", 0);
                            WarnPriceBoundOnce(L"discount-rewrite", nameTok, tok);
                        }
                        else swprintf_s(pbuf, L"%d", (int)(p * k + 0.5f));
                        rebuilt += L"|"; rebuilt += pbuf;
                    }
                    ++idx;
                    if (bar2 == std::wstring::npos) break;
                    pos = bar2 + 1;
                }
                out = rebuilt;
            }
        }

        // ★ v1.25.0：把【每个词条 × 每个等级】的最终单价直接算好推给面板。
        //   背景（2026-09-30 定案）：面板的层级系数是硬编在蓝图里的 `(SelTier+1)/2`，
        //   它**不解析** `||TIERS|` 段 ⇒ 服务端把 tier2/3 从 1.5/2 改成 1.25/1.5 之后，
        //   面板仍按旧的 1/1.5/2 算 ⇒ 面板显示 1360 而实扣 1020（两边算法不一致）。
        //   做法：把"折后基础价 × 层级系数"在这里算完，面板只按等级取值、不再乘层级
        //   （物种系数仍由面板自己乘 —— 它已经能正确解析 `||SPECIES|` 段）。
        //   格式：||PRICES3|词条名=价1,价2,价3|词条名=价1,价2,价3
        //   取整与 ComputePriceWith 保持一致：floor(x + 0.5)
        //   ⚠ 注意：本段是在上面的折扣块之后才拼到 out 上的，所以不会被 `idx % 2` 的
        //     折扣循环碰到（那段只处理 POINTS|余额|名|价|… 的原始结构）。
        //  prices3sw（2026-10-07）：本段默认不发（emit_prices3=0）—— 资产扫描确认面板零消费者。
        //   =1 时才做下面这套"折后基础价 × 三级系数"的三连乘与取整，拼出的串与加开关前逐位一致。
        std::wstring prices3Seg;
        if (g_emit_prices3)
        {
            prices3Seg = L"||PRICES3";
            size_t pos = 0; int idx = 0;
            std::wstring nameTok3;                    // traitfix8i：只给越界 Warn 当词条名用
            for (;;)
            {
                const size_t bar2 = out.find(L'|', pos);
                const std::wstring tok = (bar2 == std::wstring::npos) ? out.substr(pos) : out.substr(pos, bar2 - pos);
                if (idx >= 2 && (idx % 2 == 0))
                {
                    prices3Seg += L"|"; prices3Seg += tok; prices3Seg += L"=";   // 词条名
                    nameTok3 = tok;
                }
                else if (idx >= 2 && (idx % 2 == 1))
                {
                    const double unit = _wtof(tok.c_str());                     // 折后基础价
                    wchar_t pb[96];
                    //  traitfix8i（2）：三次浮点转整型各自验界（finite 且落在 [0, INT32_MAX]）。
                    //   只要有一个不满足 ⇒ 整格回退成 0,0,0 —— 必须仍是"三个逗号分隔的整数"，
                    //   少一个逗号或改格式会让面板按位取价时错位（协议格式不动，见上方格式注释）。
                    //   v0/v1/v2 与原表达式逐字符相同（unit 是 double，系数提升为 double）⇒ 合法值逐位不变。
                    const double v0 = unit * g_shop_tier_coef[0] + 0.5;
                    const double v1 = unit * g_shop_tier_coef[1] + 0.5;
                    const double v2 = unit * g_shop_tier_coef[2] + 0.5;
                    if (!PriceIntFit(v0) || !PriceIntFit(v1) || !PriceIntFit(v2))
                    {
                        swprintf_s(pb, L"%d,%d,%d", 0, 0, 0);
                        WarnPriceBoundOnce(L"PRICES3", nameTok3, tok);
                    }
                    else swprintf_s(pb, L"%d,%d,%d", (int)v0, (int)v1, (int)v2);
                    prices3Seg += pb;
                }
                ++idx;
                if (bar2 == std::wstring::npos) break;
                pos = bar2 + 1;
            }
        }
        else if (!g_emit_prices3_suppress_logged.exchange(true))
        {
            //  开关关掉导致本段不发出 ⇒ 记一条日志（只记一次，避免每推送周期刷屏）
            Log::GetLog()->info("[ZeroARKTrait] emit_prices3=0 -> ||PRICES3| segment is not emitted (logged once)");
        }

        // 把恐龙价值表和等级系数一起带给面板，
        //   让面板能在本地算出"这只龙、这个词条、这个等级"的实付总价。
        //   格式（用 `||` 分段，面板按 `||` 切）：
        //     ||SPECIES|物种=系数|物种=系数…
        //     ||TIERS|1=1|2=1.5|3=2
        //   两张表都来自插件自己的 ini（零第三方依赖）。
        //  先推这只玩家附近每一只已驯服龙的"名字 → 系数"别名
        //   真机铁证（2026-09-28）：面板底部价 = 折后单价 × 等级系数 × 物种系数，而面板的"物种串"
        //   取的是 `Get Dino Descriptive Name` —— **驯服龙带自定名时它给的就是龙名**（如「大肥鱼啥子」）⇒
        //   拿龙名去比物种表（`Dodo` / `渡渡鸟`）永远比不中 ⇒ 面板 SpeciesCoef 回落到 1.0
        //   于是面板显示 1360（= 680 × 2 × 1.0）而实际扣 204（= 800 × 2 × 0.15 × 0.85）⇒ 差 6.6 倍
        //   别名两张都推：① 玩家自定龙名（TamedName）② 插件口径的物种名（DinoSpecies）
        //   ⇒ 面板不管手里拿到哪一个，都能命中和扣费同一个系数
        //   注意：别名必须排在物种表**最前面**（面板的匹配是"第一个命中的键赢"）
        std::wstring aliasSeg;
        if (pcForAlias != nullptr)
        {
            // Keep aliases for legacy price previews, scoped to the same animals as the panel.
            const float panelRadius=static_cast<float>(TraitWorld::PanelRange(g_cfg.list_radius));
            const auto nearList=CollectTamedNear(pcForAlias,panelRadius,120,nullptr,true);
            std::set<std::wstring> seenAliases;
            // 收集 (键, 系数)，然后按键长降序排 —— 面板的匹配是"第一个命中的键赢"，
            //   长键更具体 ⇒ 必须先比 否则一只叫「Par」的龙会把它那份系数套到 Parasaur 头上
            std::vector<std::pair<std::wstring, std::wstring> > kv;
            for (size_t i = 0; i < nearList.size(); ++i)
            {
                wchar_t vbuf[32];
                swprintf_s(vbuf, L"%g", SpeciesCoefOf(nearList[i].blueprint));
                const std::wstring cand[2] = { SanitizeShopKey(nearList[i].name), SanitizeShopKey(nearList[i].species) };
                for (int k = 0; k < 2; ++k)
                {
                    if (cand[k].empty()) continue;
                    if (!seenAliases.insert(cand[k]).second) continue;
                    kv.push_back(std::make_pair(cand[k], std::wstring(vbuf)));
                }
            }
            std::stable_sort(kv.begin(), kv.end(),
                [](const std::pair<std::wstring, std::wstring>& x,
                   const std::pair<std::wstring, std::wstring>& y) { return x.first.size() > y.first.size(); });
            for (size_t i = 0; i < kv.size(); ++i)
            {
                aliasSeg += L"|"; aliasSeg += kv[i].first; aliasSeg += L"="; aliasSeg += kv[i].second;
            }
        }
        if (!g_shop_species_table.empty() || !aliasSeg.empty())
        {
            out += L"||SPECIES";
            out += aliasSeg;                       //  别名在前（第一个命中就赢）
            for (size_t i = 0; i < g_shop_species_table.size(); ++i)
            {
                wchar_t vbuf[32];
                swprintf_s(vbuf, L"%g", g_shop_species_table[i].second);
                out += L"|";
                out += g_shop_species_table[i].first;
                out += L"=";
                out += vbuf;
            }
        }
        {
            wchar_t buf[128];
            //  prices3sw（2026-10-07）：`||TIERS|` 段默认不发（emit_tiers=0）—— 资产扫描确认面板零消费者
            //   （面板的层级系数走下面的 `||TIERCOEF|`，它**不受本开关影响**）。
            //   =1 时照旧拼出，与加开关前逐位一致。
            if (g_emit_tiers)
            {
                swprintf_s(buf, L"||TIERS|1=%g|2=%g|3=%g",
                           g_shop_tier_coef[0], g_shop_tier_coef[1], g_shop_tier_coef[2]);
                out += buf;
            }
            else if (!g_emit_tiers_suppress_logged.exchange(true))
            {
                //  开关关掉导致本段不发出 ⇒ 记一条日志（只记一次，避免每推送周期刷屏）
                Log::GetLog()->info("[ZeroARKTrait] emit_tiers=0 -> ||TIERS| segment is not emitted (logged once)");
            }

            // ★ v1.25.1：再推一段"纯数字、逗号分隔"的层级系数，专供面板用。
            //   背景（2026-09-30）：面板的层级系数硬编在蓝图里、且不解析上面那段 `名=值` 格式；
            //   而 `1/1.25/1.5` 这类值是**从配置读出来的**，所以只能推给它。
            //   面板接法（全部是现成节点）：
            //     Get TIERCOEF → Split(分隔符 ",") → Array_Get(SelTier - 1) → Conv_StringToDouble
            //     → 再乘 SelPrice × SpeciesCoef → Round
            //   ⚠ 索引要减 1：SelTier 是 1/2/3（玩家眼里的等级），数组下标是 0/1/2。
            swprintf_s(buf, L"||TIERCOEF|%g,%g,%g",
                       g_shop_tier_coef[0], g_shop_tier_coef[1], g_shop_tier_coef[2]);
            out += buf;
        }
        // ★ v1.25.0：把已经算好的"每个词条 × 每个等级"的最终单价拼上去。
        //   面板改成按等级直接取这一格，不再自己乘 (SelTier+1)/2 —— 从根上消除
        //   "面板硬编系数 vs 服务端配置系数"两边不一致的问题。
        //   prices3sw：emit_prices3=0（默认）时上面没算 ⇒ prices3Seg 是空串，此行等于不拼。
        out += prices3Seg;
        // KEY precedes HUD fields; template remains literal for the client.
        out += BuffIconProtocol::Segments(g_shop_ui_key_emit ? g_shop_ui_key : L"", g_shop_ui_buff_icon,
                                          MsgRaw(L"ui_buff_name"), MsgRaw(L"ui_buff_tip_template"));
        // 把商店名带给面板（面板显示在标题上；名字来自语言文件的 shop_name）
        {
            const std::wstring title = Msg(L"shop_name");
            if (!title.empty() && title.compare(0, 5, L"[msg:") != 0)
            {
                wchar_t buf[256];
                swprintf_s(buf, L"||TITLE|%s", title.c_str());
                out += buf;
            }
        }
        // 把面板底部的使用提示带给面板（来自语言文件的 ui_hint；中英各一份）
        {
            const std::wstring hint = Msg(L"ui_hint");
            if (!hint.empty() && hint.compare(0, 5, L"[msg:") != 0)
            {
                wchar_t buf[256];
                swprintf_s(buf, L"||HINT|%s", hint.c_str());
                out += buf;
            }
        }
        //  v1.23.2（B）：把上一次下单被拒的原因搭车带回面板（客户端 mod 还没认这个 KEY 时它静默忽略）
        if (!eosId.empty())
        {
            std::wstring err;
            {
                std::lock_guard<std::mutex> lk(g_push_mu);
                std::map<std::wstring, std::wstring>::iterator ie = g_pending_error.find(eosId);
                if (ie != g_pending_error.end()) { err = ie->second; g_pending_error.erase(ie); }   // 只带一次
            }
            if (!err.empty()) out += L"||ERR|" + err;
        }

        // Wheel label uses the same effective key and safe template rules as HUDNAME.
        out += BuffIconProtocol::WheelSegment(MsgRaw(L"wheel_entry"), g_shop_ui_key_emit ? g_shop_ui_key : L"");
        // 把面板所有静态文案一次性带过去
        //   格式：||UI|控件名=文案|控件名=文案…
        //   面板侧用 Get Widget From Name 按名字套用 ⇒ 以后加文案只要 ini 加一行 + 控件名字对上
        {
            static const wchar_t* kUiKeys[] = {
                L"Text_LeftTitle", L"Text_RightTitle",
                L"Text_T1", L"Text_T2", L"Text_T3", L"Text_Clear",
                L"Text_Confirm", L"Text_Close", L"Text_Selection",
                L"QuoteSelectText", L"QuoteWaitText", L"QuoteErrorText", L"QuoteTimeoutText", L"QuoteSelectionFormat",
                L"PurchaseCheckingText", L"PurchasePendingText", L"PurchaseBusyText", L"PurchaseUnavailableText", L"PurchaseModeUnavailableText",
                L"PurchaseReviewText", L"PurchaseRejectedText", L"PurchaseDeliveredText", L"PurchaseRefundedText", L"PurchaseLegacyReviewText", L"PurchaseBalanceUnknownText",
                L"Text_SearchDinoHint", L"Text_SearchTraitHint",
                //  v1.23.16/17：给面板的三条"格式模板"（面板拿它填自己的数据）
                //   `Fmt_Points` = 右上角点数格（面板那块 `Format Text("Points: {0}")` 读它）
                //   `Fmt_Lvl`    = 龙行等级（`{0} lvl` / `{0} 级`）
                //   `Fmt_Sel`    = 选中行（`Selected: {0} {1} · Tier {2} · {3} pts`）
                //   为什么不用整句推送：点数/等级/选中行都是**面板本地拼的**，插件不知道值与顺序
                L"Fmt_Points", L"Fmt_Lvl", L"Fmt_Sel", L"Fmt_Price",
                nullptr
            };
            std::wstring ui = L"||UI";
            bool any = false;
            for (int i = 0; kUiKeys[i] != nullptr; ++i)
            {
                //  v1.23.16/17：`Fmt_*` 是"格式模板"（带 {0}/{1} 占位符，面板自己填数据）
                //   原来是硬编在 mod 里的中文 （`点数：{0}` / `{0} 级` / `已选：…`）⇒ 改成插件推、随 msg_lang 切
                // `Fmt_*` 必须走 `MsgRaw()` —— 走 `Msg()` 会让占位符被替换成空串
                //   （2026-09-28 真机：面板显示 `分`、龙行显示 `级` 却没有数字 ⇒ 根因就是这个）
                const bool is_fmt = (std::wstring(kUiKeys[i]).compare(0, 4, L"Fmt_") == 0 || std::wstring(kUiKeys[i]) == L"QuoteSelectionFormat");
                std::wstring v = is_fmt ? MsgRaw(kUiKeys[i]) : Msg(kUiKeys[i]);
                if (v.empty() || v.compare(0, 5, L"[msg:") == 0) continue;
                // UI protocol uses | as a delimiter; keep configured text inside its value.
                for (wchar_t& ch : v) if (ch == L'|') ch = L' ';
                ui += L"|"; ui += kUiKeys[i]; ui += L"="; ui += v;
                any = true;
            }
            if (any) out += ui;
        }
        return out;
    }

    // ===== v1.12.0 M4b：把缓存的价目下发给客户端 mod =====
    //   通道：客户端 mod 的 buff 上有个「在拥有的客户端上运行」事件 ApplyShopData(Data: String)
    //   ⇒ 服务器侧 ProcessEvent 调它，UE 会自己把它 RPC 到该 buff 的 owning client
    //   （写法照抄官方 Actor.h:1944 的 ProcessEvent(ClassField()->FindFunctionByName(...), &params)）
    //
    //   v1.13.0 M4c：**改成按玩家下发** ——
    //    坑：APrimalBuff 基类**没有** owner 访问器（只有子类 APrimalBuff_Grappled 有 MyOwner）
    //     ⇒ 不能"遍历 buff 再问它属于谁" ⇒ **反过来查**：
    //     遍历 AShooterPlayerController ⇒ 取它的角色 ⇒ 在这个角色的 BuffsField() 里找我们的 buff
    static UClass* g_shop_buff_class = nullptr;
static int g_auto_attach_done = 0;   // 自动挂 TraitShop_Buff 只允许一次（防每 30 秒重复挂）

// DIAG：排查"面板自己消失 + 输入锁死（UI Only 卡住）"
//   怀疑 shop buff 会被重建/过期 ⇒ 面板跟着没了，而输入模式没人恢复。
//   这里记录 shop buff 的实例地址/数量/寿命，只在变化时打印一行。
static void* g_diag_buff_addr = nullptr;
static int   g_diag_buff_count = -1;
    // （g_shop_push_last 的声明已并入上方 v1.12.0 缓存段 —— 改成了原子量）
static int g_shop_buff_state = 0;   // 0=未知 1=已加载 -1=找不到（只打一次日志，别每 30 秒刷屏）

    struct FApplyShopDataParams { FString Data; };   // UE 按事件参数声明顺序摆参数块

    bool IsShopBuff(APrimalBuff* b) {
        if (!b) return false;
        UClass* bc=b->ClassField();
        if (!bc) return false;
        if (bc==g_shop_buff_class) return true;
        const FString n=bc->NameField().ToString();
        return std::wstring(*n)==L"TraitShop_Buff_C";
    }
    bool IsLiveShopBuff(APrimalBuff* b) {return IsShopBuff(b) && !b->bDeactivated().Get();}

    // 给单个玩家推一小段载荷（面板报价用）
    //   为什么能推"半截"：面板的 ApplyShopData 是按 `||` 分段逐段处理的，
    //   只带 `UI|…` 一段 ⇒ 只有那一段生效，其它（价目/物种表/列表）**不会被清空**
    bool PushShopPayload(AShooterPlayerController* pc, const std::wstring& payload)
    {
        auto* ch=TraitWorld::Resolve(pc).survivor;
        if (!ch) return false;
        TArray<APrimalBuff*>& buffs = ch->BuffsField();
        for (int i = 0; i < buffs.Num(); ++i)
        {
            APrimalBuff* b = buffs[i];
            if (!IsLiveShopBuff(b)) continue;
            auto* fn=b->ClassField()->FindFunctionByName("ApplyShopData", EIncludeSuperFlag::IncludeSuper);
            if (!fn) continue;
            FApplyShopDataParams p;
            p.Data = FString(payload.c_str());
            b->ProcessEvent(fn, &p);
            return true;
        }
        return false;
    }

    // 面板报价：把 `UI|键=值|键=值` 这段推给某个玩家
    // **必须推整条载荷**，不能只推 `UI|…`
    //   2026-09-28 真机踩雷（主人截图抓的）：v1.23.21 的 `算价` 只推 `UI|Text_Selection=…|PRICE=204`
    //   ⇒ 面板按 `||` 切段后，**第 0 段被当成 `POINTS|点数|词条|价|…` 解析**
    //   ⇒ 点数栏显示成 `Text_Selection=已选：…`、右栏词条清空、还多出一行 `PRICE=204`
    //   （根因：`ApplyShopData` 的循环跑完后无条件用「第 0 段」重建点数+词条列表）
    //   修法：先取和周期推送一模一样的整条载荷`ShopDataForPlayer(...)`，再把 `||UI|…` 追到**末尾**
    //   —— 末尾的 UI 段在重建列表之前就已生效，且重建只动列表、不动 `Text_Selection`
    bool PushPanelUi(AShooterPlayerController* pc, const std::wstring& uiBody)
    {
        if (pc == nullptr) return false;
        const FString cname = pc->GetCharacterName();
        FString eos = pc->GetEOSId();
        const std::wstring full = ShopDataForPlayer(cname, std::wstring(*eos), pc) + L"||UI|" + uiBody;
        return PushShopPayload(pc, full);
    }

    // ============ testentry：进服/离服接收函数（把"从引擎拿事件"与"处理事件"分开）============
    //   原来这套"玩家会话状态机"（新会话判定 / 重连判定 / 进服提醒排队 / 强制重推 / 下线清理）
    //   整个内嵌在 PushShopDataToBuff 的引擎轮询里 —— 没有真人 Controller 就没法单独测。
    //   现在拆成两个【只吃数据、不碰引擎】的接收函数：
    //     · JoinSessionOnSeen(eos, 会话令牌, now)：喂"这个玩家本 Tick 在线"这一个事实，
    //       返回本 Tick 该做的会话动作（新会话/重连/强制重挂/到点该发进服提醒）。
    //       它只读写 g_join_state / g_join_tip_* / g_force_push_left 这几张表，绝不调引擎。
    //     · JoinSessionSweep(seen)：喂"本 Tick 在线集合"，清理已下线玩家的会话状态。
    //   引擎动作（挂 buff / ProcessEvent 推数据 / Say 发提醒）仍留在 PushShopDataToBuff 里。
    //   行为保证：PushShopDataToBuff 按同样顺序调用它们，状态迁移与日志与改动前逐条一致。
    struct JoinSessionAct
    {
        bool newSession = false, reconnect = false, respawn = false;
        bool forceAttach = false, queueJoinTip = false, sendJoinTip = false;
        int forcePushLeft = 0;
    };

    // Unlike join notifications, a fresh push is required even when join_tip=0.
    // The optional maps isolate the existing in-plugin self-test from live sessions.
    JoinSessionAct JoinSessionOnSeen(const std::wstring& eos, const ShopSession::Owner& owner,
            unsigned long long now, std::map<std::wstring,int>* pJoinState=nullptr,
            std::map<std::wstring,unsigned long long>* pTipDue=nullptr,
            ShopSession::Owners* pOwners=nullptr, std::map<std::wstring,int>* pForceLeft=nullptr)
    {
        JoinSessionAct act;
        if (eos.empty() || !owner.player) return act;
        std::lock_guard<std::mutex> lock(g_push_mu);
        auto& sessions=pJoinState ? *pJoinState : g_join_state;
        auto& due=pTipDue ? *pTipDue : g_join_tip_due;
        auto& owners=pOwners ? *pOwners : g_shop_owners;
        auto& force=pForceLeft ? *pForceLeft : g_force_push_left;
        auto it=sessions.find(eos);
        auto previous=owners.find(eos);
        act.newSession=it==sessions.end() || previous==owners.end();
        act.forceAttach=!act.newSession && it->second==1;
        act.reconnect=!act.newSession && owner.controller!=previous->second.controller;
        act.respawn=!act.newSession && !act.reconnect && owner!=previous->second;
        sessions[eos]=2;
        if (act.newSession || act.reconnect || act.respawn) {
            owners[eos]=owner;
            act.forcePushLeft=force[eos]=(std::max)(force[eos],5);
            if (!pOwners) g_last_pushed.erase(eos);
            if (g_shop_join_tip && (act.newSession || act.reconnect)) {
                due[eos]=now+static_cast<unsigned long long>(g_shop_join_tip_delay)*1000ULL;
                act.queueJoinTip=true;
            }
        }
        if (!g_shop_join_tip) due.erase(eos);
        auto tip=due.find(eos);
        if (tip!=due.end() && now>=tip->second) {
            act.sendJoinTip=true;
            due.erase(tip);
        }
        return act;
    }

    // Caller holds g_push_mu for live maps. The plugin's built-in tests use only local maps.
    void JoinSessionSweep(const std::map<std::wstring, int>& pass_seen,
                          std::map<std::wstring, int>* pJoinState = nullptr,
                          std::map<std::wstring, std::wstring>* pLastPushed = nullptr,
                          std::map<std::wstring, unsigned long long>* pTipDue = nullptr,
                          ShopSession::Owners* pOwners = nullptr)
    {
        std::map<std::wstring, int>& joinState = (pJoinState != nullptr) ? *pJoinState : g_join_state;
        std::map<std::wstring, std::wstring>& lastPushed = (pLastPushed != nullptr) ? *pLastPushed : g_last_pushed;
        std::map<std::wstring, unsigned long long>& tipDue = (pTipDue != nullptr) ? *pTipDue : g_join_tip_due;
        ShopSession::Owners& owners = (pOwners != nullptr) ? *pOwners : g_shop_owners;
        for (std::map<std::wstring, int>::iterator itj = joinState.begin(); itj != joinState.end(); )
        {
            if (pass_seen.find(itj->first) == pass_seen.end()) itj = joinState.erase(itj);
            else ++itj;
        }
        for (std::map<std::wstring, std::wstring>::iterator ip = lastPushed.begin(); ip != lastPushed.end(); )
        {
            if (pass_seen.find(ip->first) == pass_seen.end()) ip = lastPushed.erase(ip);
            else ++ip;
        }
        for (std::map<std::wstring, unsigned long long>::iterator itt = tipDue.begin(); itt != tipDue.end(); )
        {
            if (pass_seen.find(itt->first) == pass_seen.end()) itt = tipDue.erase(itt);
            else ++itt;
        }
        for (ShopSession::Owners::iterator itv = owners.begin(); itv != owners.end(); )
        {
            if (pass_seen.find(itv->first) == pass_seen.end()) itv = owners.erase(itv);
            else ++itv;
        }
    }

    void ShopFinishPass(const std::map<std::wstring,int>& seen)
    {
        std::lock_guard<std::mutex> lock(g_push_mu);
        JoinSessionSweep(seen);
        g_cold_status.KeepOnline(seen);
        for (auto it=g_force_push_left.begin();it!=g_force_push_left.end();) {
            if (!seen.count(it->first)) it=g_force_push_left.erase(it);
            else ++it;
        }
    }
    ShopSession::Owner CurrentShopOwner(AShooterPlayerController* pc, const TraitWorld::Player& player)
    {
        if (!pc || !player.id || !player.survivor) return {};
        FWeakObjectPtr a{},b{}; a=pc; b=player.survivor;
        return {{a.ObjectIndex,a.ObjectSerialNumber},{b.ObjectIndex,b.ObjectSerialNumber},player.id};
    }
    bool ColdStatusPending(unsigned long long now)
    {
        std::lock_guard<std::mutex> lock(g_push_mu);
        return g_cold_status.Any(now);
    }
    void ReplyShopStatus(AShooterPlayerController* pc,const std::wstring& eosWide,const std::wstring& sid);
    void PushShopDataToBuff(bool coldOnly=false)
    {
        // 外部没推时，插件自己的价目表也算"有数据" ——
        //   否则这一行 return 会把自动挂 buff一起跳过，玩家按开面板键毫无反应
        bool extPriceEmpty = false;
        { std::lock_guard<std::mutex> lk(g_price_mu); extPriceEmpty = g_shop_price_text.empty(); }   // 线程修复：加锁读
        if (extPriceEmpty && g_shop_price_table.empty()) return;

        UWorld* world = AsaApi::GetApiUtils().GetWorld();
        if (world == nullptr) return;

        if (g_shop_buff_class == nullptr)
        {
            g_shop_buff_class = UVictoryCore::BPLoadClass(
                FString(L"Blueprint'/ZeroTraitUI/TraitShop_Buff.TraitShop_Buff_C'"));
            if (g_shop_buff_class == nullptr)
            {
                if (g_shop_buff_state != -1)   //  只在状态变化时记一次，免得 mod 不在场时每 30 秒一行
                {
                    g_shop_buff_state = -1;
                    Log::GetLog()->warn("[ZeroARKTrait] mod buff class NOT found (ZeroTraitUI not installed?)");
                }
                return;
            }
            g_shop_buff_state = 1;
            Log::GetLog()->info("[ZeroARKTrait] mod buff class loaded OK");
        }

        TArray<AActor*> pcs;
        UGameplayStatics::GetAllActorsOfClass(world, AShooterPlayerController::StaticClass(), &pcs);
        if (pcs.Num()==0) { ShopFinishPass({}); return; }

        // 日志要打真实载荷长度—— 原来打的是 g_shop_price_text.size()（外部缓存）
        //    ⇒ 插件自读价目时那行永远是 len=0，误导排查
        size_t payloadLen = 0;

        int pushed = 0;
        int skipped = 0;   // 因为"载荷没变"而跳过的次数（日志要打出来，免得再误导）
        int online = 0;
        std::map<std::wstring, int> pass_seen;   // 本轮在线集合（用来清理"已下线"的状态）
        for (AActor* a : pcs)
        {
            AShooterPlayerController* pc = static_cast<AShooterPlayerController*>(a);
            if (pc == nullptr) continue;
            // A possessed pawn may be unavailable for a frame on a mount transition.
            // Keep the connected session warm. Never push or attach until the rider validates.
            const std::wstring eosP(*pc->GetEOSId());
            if (eosP.empty()) continue;
            if (pc->NetConnectionField().Get()) pass_seen[eosP]=1;
            const auto player=TraitWorld::Resolve(pc);
            auto* ch=player.survivor;
            if (!ch) continue;
            const auto owner=CurrentShopOwner(pc,player);
            if (coldOnly) {
                std::lock_guard<std::mutex> lock(g_push_mu);
                if (!g_cold_status.Wants(eosP,owner)) continue;
            }
            pass_seen[eosP]=1;
            ++online;
            const FString cname = pc->GetCharacterName();
            TArray<APrimalBuff*>& buffs = ch->BuffsField();

            // 修"每 30 秒重复挂 buff"的真凶。
            //   实测（2026-09-22）：日志同时出现 `has=false byName=false`（判据失败）
            //   与 `pushed=1`（同一个判据却成功）—— 说明两处遍历看到的列表不是同一批，
            //   而且蓝图实例的类 与 BPLoadClass 返回的类对象并不相等，
            //   FName 直接比也不可靠。结果：每 30 秒新挂一个 buff，
            //   数据却推给新挂的那个⇒ 新 buff 的 mod 侧变量（PanelRef）是空的
            //   ⇒ 面板的 ApplyShopData 永远收不到数据 ⇒ 右栏永远空。
            //   修法：用类名字符串包含 TraitShop_Buff这个判据（我们自己 mod 的类名固定），
            //   并让"判有没有""推给谁"两处用同一个函数。
            // Ignore deactivated instances during both discovery and dispatch.

            //  玩家（重新）进来时，先把他身上那个旧shop buff 摘掉 ⇒ 下一轮强制重挂
            //   为什么必须这样：服务器侧的 buff 一直存在 ⇒ 原来"有就不挂" ⇒ 客户端手里那份是旧副本、
            //   永远不刷新 ⇒ 每次都得重开游戏才能看到轮盘条目
            //
            //  testentry：会话状态机（新会话/重连/进服提醒排队/强制推送/到点发提醒）已抽成
            //    JoinSessionOnSeen（只吃 eos + 会话令牌 + now，不碰引擎）。这里只剩引擎动作：
            //    发提醒（Say）与用 force_attach 决定是否重挂 buff。
            bool force_attach = false;
            {
                const auto& eosJ=eosP;
                const JoinSessionAct act = JoinSessionOnSeen(eosJ, owner, GetTickCount64());
                if (act.forceAttach) force_attach = true;
                if (act.sendJoinTip)
                {
                    // 到点就发"进服提醒"（照 HLNA 的通道：SendServerMessage 彩色一行）
                    { const std::wstring raw = Msg(L"join_tip", g_shop_ui_key); SayRich(pc, Msg(L"join_tip", ChatSafeValue(g_shop_ui_key)), &raw); }
                    Log::GetLog()->info("[ZeroARKTrait] join tip sent to {}", AsaApi::Tools::Utf8Encode(eosJ));
                }
            }

            {
                bool hasShopBuff = false;

                for (int i = 0; i < buffs.Num(); ++i)
                {
                    if (!IsLiveShopBuff(buffs[i])) continue;
                    hasShopBuff = true; break;
                }
                if ((!hasShopBuff || force_attach) && g_ui_enabled)   // 重连时强制重挂
                {
                    TSubclassOf<APrimalBuff> cls(g_shop_buff_class);
                    // 第 5 个参数 = bForceOnClient 必须传 true
                    //   传 false ⇒ buff 只挂在服务端，客户端身上没有这个 buff
                    //   ⇒ 轮盘条目（客户端从自己身上的 buff 收 GetMultiUseEntriesFromBuffs）
                    //   永远不出现 （单机因为客户端=服务端，所以看起来正常）
                    APrimalBuff* nb = APrimalBuff::StaticAddBuff(cls, ch, nullptr, nullptr, true);
                    Log::GetLog()->info("[ZeroARKTrait] auto-attach TraitShop_Buff -> {}  [DIAG buffs={} online={}]",
                                        (nb != nullptr ? "OK" : "FAILED"), buffs.Num(), online);
                    // 刚挂上新 buff ⇒ 立刻推一次（别让玩家按 F2 干等一个周期）
                    std::lock_guard<std::mutex> lock(g_push_mu);
                    g_last_pushed.erase(eosP);
                    g_force_push_left[eosP]=(std::max)(g_force_push_left[eosP],5);
                }
            }

            for (int i = 0; i < buffs.Num(); ++i)
            {
                APrimalBuff* b = buffs[i];
                if (!IsLiveShopBuff(b)) continue;

                //  注意：这里必须用窄字符串"ApplyShopData" —— AsaApi 只导出了 FName 的
                //   窄字符构造；宽字符版 FName(const wchar_t*, EFindName) 会 LNK2019（官方范例
                //   Actor.h:1944 的 ProcessEvent(FindFunctionByName("IsDead", ...)) 也是窄串）
                UFunction* fn = b->ClassField()->FindFunctionByName("ApplyShopData", EIncludeSuperFlag::IncludeSuper);
                if (fn == nullptr) continue;
                FApplyShopDataParams p;
                const std::wstring payload = ShopDataForPlayer(cname, eosP, pc);
                payloadLen = payload.size();
                //  载荷没变 ⇒ **不再重复推** （面板每收一次都会往控件里写，
                //   把玩家正在输入的搜索框内容刷掉）
                int forceLeft = 0; bool unchanged = false;
                { std::lock_guard<std::mutex> lk(g_push_mu);
                  forceLeft = g_force_push_left[eosP];
                  std::map<std::wstring, std::wstring>::iterator ip = g_last_pushed.find(eosP);
                  unchanged = (ip != g_last_pushed.end() && ip->second == payload); }
                if (forceLeft <= 0 && unchanged && !force_attach) { ++skipped; break; }
                { std::lock_guard<std::mutex> lk(g_push_mu); g_last_pushed[eosP] = payload; }
                p.Data = FString(payload.c_str());
                b->ProcessEvent(fn, &p);
                { std::lock_guard<std::mutex> lk(g_push_mu); if (g_force_push_left[eosP] > 0) --g_force_push_left[eosP]; }   // 强制次数用完就恢复"载荷没变不推"
                ++pushed;
                break; // Exactly one live recipient per controller per pass.
            }
            // Never append a deferred status to another player's or a previous survivor's data.
            std::wstring readySid;
            const auto now=GetTickCount64();
            {
                std::lock_guard<std::mutex> lock(g_push_mu);
                if (g_cold_status.Wants(eosP,owner) &&
                    ShopSession::Ready(g_shop_owners,g_last_pushed,eosP,owner))
                    readySid=g_cold_status.Take(eosP,owner,now);
            }
            if (!readySid.empty()) ReplyShopStatus(pc,eosP,readySid);
            // DIAG（只在变化时打印）：shop buff 的实例地址 / 数量 / 寿命
            //   **故意只用"直接字段读取"**（地址/数量/DeactivateAfterTime），
            //   不再调用 GetRemainingTime() —— 那是一次"按名字找引擎函数"的 NativeCall，
            //   万一解析不到会在 Tick hook 里出事，把 hook 整个搞哑（本次就是这么怀疑的）。
            if (Log::GetLog()->should_log(spdlog::level::debug)) {
                void* addr = nullptr; int cnt = 0; int live = 0; float dat = -1.f;
                bool deact = false, hasBP = false, allowSelf = false;
                std::wstring cls = L"?";
                for (int i = 0; i < buffs.Num(); ++i)
                {
                    APrimalBuff* bb = buffs[i];
                    if (!IsShopBuff(bb)) continue;
                    const bool dead = bb->bDeactivated().Get();
                    if (cnt == 0)
                    {
                        addr = bb; dat = bb->DeactivateAfterTimeField(); deact = dead;
                        allowSelf = bb->bAllowMultiUseEntriesFromSelf().Get();
                        UClass* bc = bb->ClassField();
                        if (bc != nullptr)
                        {
                            const FString n = bc->NameField().ToString();
                            cls = std::wstring(*n);
                            hasBP = (bc->FindFunctionByName("BPGetMultiUseEntries", EIncludeSuperFlag::IncludeSuper) != nullptr);
                        }
                    }
                    if (!dead) ++live;
                    ++cnt;
                }
                static int diagLive = -1;
                if (addr != g_diag_buff_addr || cnt != g_diag_buff_count || live != diagLive)
                {
                    g_diag_buff_addr = addr; g_diag_buff_count = cnt; diagLive = live;
                    Log::GetLog()->debug("[ZeroARKTrait] DIAG shopbuff count={} live={} deact={} hasBPGetMultiUse={} allowSelf={} DeactivateAfter={:.1f} cls={} addr={}",
                        cnt, live, deact, hasBP, allowSelf, dat,
                        AsaApi::Tools::Utf8Encode(cls), (void*)addr);
                }
            }
        }
        // 清理已下线玩家的状态 ⇒ 他下次进来又算"新会话"，再走一次摘+重挂
        //  testentry：四张表的清理已抽成 JoinSessionSweep（只吃在线集合，不碰引擎）
        // A targeted pass cannot infer which other players have left.
        if (!coldOnly) ShopFinishPass(pass_seen);

        size_t extCacheLen = 0;
        { std::lock_guard<std::mutex> lk(g_price_mu); extCacheLen = g_shop_price_text.size(); }   // 线程修复：加锁读
        Log::GetLog()->debug("[ZeroARKTrait] pushed shop data: pushed={} skippedUnchanged={} online={} payloadLen={} (extCache={})",
                            pushed, skipped, online, payloadLen, extCacheLen);
    }

    // ===== v1.12.0 M4b：给 mod 下发的数据缓存（由机器人经 RCON 推上来）=====
    //   （g_shop_price_text / g_shop_dirty 的声明已提到本段上方）

    // 价目表分块缓存（flag=0 首块重置，其余追加）—— 与 Trait 面板文本同一套约定
    //   价格同源收口（2026-10-07）：功能保留不删（别人的脚本可能还在用），
    //   但回执/日志里要能看出"这次推来的价会不会被采纳"（与 ShopDataForPlayer 同一口径：
    //   内置表空 ⇒ 采纳外部；与内置表逐条一致 ⇒ 采纳外部；不一致 ⇒ 忽略外部、改用内置表）。
    //   分块推送时按【当前缓存全文】判定（末块到齐才算最终结论）。
    std::wstring CacheShopPrice(const std::wstring& tail)
    {
        std::vector<std::wstring> tt;
        Split(Trim(tail), tt);
        if (tt.size() < 2) return L"ERR: 参数不足（用法: Trait 缓存价目 <0|1> <正文>）";
        //  traitfix8c（4b）：分块 flag 只认协议值 0（首块重置）/ 1（续块追加）——
        //   原来走 _wtoi：手写的 "x0"/"00abc" 之类会被当成 0/其它 ⇒ 非零垃圾误触发清空缓存、
        //   或把说不清的值当追加收下。非法值拒绝整块并 warn，不许当别的意思。
        if (tt[0] != L"0" && tt[0] != L"1")
        {
            Log::GetLog()->warn("[ZeroARKTrait] shop price chunk REJECTED: flag must be 0 or 1, got [{}]",
                                AsaApi::Tools::Utf8Encode(tt[0]));
            return L"ERR: 分块标志必须是 0 或 1，收到 [" + tt[0] + L"]（未写入缓存）";
        }
        const int flag = (tt[0] == L"0") ? 0 : 1;
        std::wstring body = Trim(tail.substr(tail.find(L' ') + 1));
        std::wstring ext;
        size_t totalAfter = 0;
        {
            std::lock_guard<std::mutex> lk(g_price_mu);   // 线程修复：与 Tick 的读并发 ⇒ 加锁
            if (flag == 0) g_shop_price_text.clear();
            g_shop_price_text += body;
            totalAfter = g_shop_price_text.size();
            ext = g_shop_price_text;                       // 取一份快照用于判定
        }
        g_shop_dirty = true;
        g_shop_push_last = 0;   // 刚收到新数据 ⇒ 下一个 Tick（≤1 秒）立刻下发
        //  判定"这次推来的价会不会被采纳"（口径与 ShopDataForPlayer 完全一致）
        std::wstring verdict;
        if (g_shop_price_table.empty())
            verdict = L"内置价表为空 → 采纳外部价目";
        else
        {
            std::wstring firstDiff;
            const int diffN = ExternalPriceDiffCount(ext, &firstDiff);
            if (diffN == 0)
                verdict = L"与内置价表逐条一致 → 采纳外部价目";
            else
                verdict = L"与内置价表不一致 " + std::to_wstring(diffN) +
                          L" 条（首个: " + firstDiff + L"）→ 已忽略外部、改用内置价表";
        }
        Log::GetLog()->info("[ZeroARKTrait] shop price cached: block flag={} len={} verdict={}",
                            flag, totalAfter, AsaApi::Tools::Utf8Encode(verdict));
        return L"OK: price cached（" + verdict + L"）";
    }

    // ===== v1.12.0 M4a 起步：找到客户端 mod 的 CCA（最小验证）=====
    //   客户端 mod（ZeroTraitUI）的 CCA 是 ASaveGameActor 子类（Actor.h:10105 AActor 派生）
    //   ⇒ 用 UGameplayStatics::GetAllActorsOfClass(Other.h:1168) 按类枚举即可。
    //   蓝图路径格式参考 ArkApiUtils.h:712 的 BPLoadClass 用法（Blueprint'<path>.<name>'）。
    static UClass* g_mod_cca_class = nullptr;   // 缓存（找到一次就记住）
    static int      g_mod_cca_state = 0;        // -1=没找到(只报一次) 1=已找到
    static int      g_mod_cca_count = -1;       // 上次看到的数量（变化才打日志）

    void ScanModCca()
    {
        if (g_mod_cca_class == nullptr)
        {
            g_mod_cca_class = UVictoryCore::BPLoadClass(
                FString(L"Blueprint'/ZeroTraitUI/CCA_ZeroTraitUI.CCA_ZeroTraitUI_C'"));
            if (g_mod_cca_class == nullptr)
            {
                if (g_mod_cca_state != -1)
                {
                    g_mod_cca_state = -1;
                    Log::GetLog()->warn("[ZeroARKTrait] mod CCA class NOT found (ZeroTraitUI not installed?)");
                }
                return;
            }
            Log::GetLog()->info("[ZeroARKTrait] mod CCA class loaded OK");
        }

        TArray<AActor*> found;
        UGameplayStatics::GetAllActorsOfClass(AsaApi::GetApiUtils().GetWorld(), g_mod_cca_class, &found);

        if (found.Num() != g_mod_cca_count)
        {
            g_mod_cca_count = found.Num();
            g_mod_cca_state = 1;
            Log::GetLog()->info("[ZeroARKTrait] mod CCA actors = {}", found.Num());
        }
    }
    // ===== M4a 验证段结束 =====

    // 线程修复（问题二）：`Trait 算价`（kind=14）的执行体 —— 只准在 Tick（游戏线程）里跑。
    //   逻辑与原 EnqueueDispatch 算价分支逐行等价（原 3868-3902 行）；差别只有回执：
    //   原来同步回 "OK: price=N" / "FAILED: …"，现在结果直接推到面板，失败只打日志。
    void RunQuoteJob(Job& j)
    {
        AShooterPlayerController* pc_q = FindPlayer(j.player);
        if (pc_q == nullptr)
        {
            Log::GetLog()->warn("[ZeroARKTrait] quote: player not found: {}", AsaApi::Tools::Utf8Encode(j.player));
            return;
        }
        const std::wstring eos_q(*pc_q->GetEOSId());

        std::wstring dinoName, species, bp_q;
        if (j.id1 != 0)
        {
            APrimalDinoCharacter* d_q = FindDinoById(j.id1, j.id2);
            if (d_q == nullptr) { Log::GetLog()->warn("[ZeroARKTrait] quote: dino not found id={}:{}", j.id1, j.id2); return; }
            dinoName = DinoNameOnly(d_q);
            bp_q = DinoBlueprint(d_q);
            species = DinoSpeciesDisplay(d_q, bp_q);
        }
        else
        {
            // 没带 id ⇒ 退到"选定 / 身边最近"（与下单同规则）
            const std::wstring me_q = std::wstring(*AsaApi::GetApiUtils().GetSteamName(pc_q));
            DinoRef sel_q;
            if (GetSelection(me_q, sel_q) && sel_q.id1 != 0)
            {
                dinoName = sel_q.name;
                species = sel_q.species;
                bp_q = sel_q.blueprint;
                if (bp_q.empty())
                {
                    APrimalDinoCharacter* d_sel = FindDinoById(sel_q.id1, sel_q.id2);
                    if (d_sel != nullptr)
                    {
                        dinoName = DinoNameOnly(d_sel);
                        bp_q = DinoBlueprint(d_sel);
                        species = DinoSpeciesDisplay(d_sel, bp_q);
                    }
                }
            }
            else
            {
                APrimalDinoCharacter* dn_q = NearestDino(pc_q, g_cfg.near_radius);
                if (dn_q != nullptr)
                {
                    dinoName = DinoNameOnly(dn_q);
                    bp_q = DinoBlueprint(dn_q);
                    species = DinoSpeciesDisplay(dn_q, bp_q);
                }
            }
        }
        const int price = ComputePrice(j.trait, j.tier, bp_q, eos_q);
        if (price < 0) { Log::GetLog()->warn("[ZeroARKTrait] quote: no price for trait {}", AsaApi::Tools::Utf8Encode(j.trait)); return; }
        const std::wstring line = Msg(L"sel_line", dinoName.empty() ? species : dinoName,
                                      DisplayTraitName(j.trait), std::to_wstring(j.tier + 1),
                                      std::to_wstring(price));
        const bool okPush = PushPanelUi(pc_q, L"Text_Selection=" + line + L"|PRICE=" + std::to_wstring(price));
        Log::GetLog()->info("[ZeroARKTrait] quote eos={} dino=[{}] species=[{}] trait={} tier={} price={} pushed={}",
                            AsaApi::Tools::Utf8Encode(eos_q), AsaApi::Tools::Utf8Encode(dinoName),
                            AsaApi::Tools::Utf8Encode(species), AsaApi::Tools::Utf8Encode(j.trait), j.tier + 1, price, okPush);
    }

    // ===== 线程修复（第二轮 kind 15~18，第三轮扩到 kind 19~21）的执行体 —— 与 RunQuoteJob 同一条规矩 =====
    //   回调线程只解析参数 + 入队 + 回一句 ASCII 短回执；引擎调用与数据库操作一律搬到这里
    //   （Tick/游戏线程）。每个执行体结束（无论成败）都往结果信箱（g_result_box）追加恰好一行，
    //   并把同一句话按 info/warn 写进插件日志；管理员用 `Trait 结果`（jieguo/lastresult）取走。
    //   信箱里的行 = 原同步分支的 reply 原文，字段与顺序逐字保留（变的只是送达渠道）。

    // kind=15：`Trait 预检` 的执行体 —— 原 EnqueueDispatch 预检分支的引擎段逐行搬入
    //   （FindPlayer / FindDinoById / NearestDino / TraitDefs / CanTraitBeAdded /
    //     GetCountOfGeneTraitStacks… / GetMaxAllowedTraits… / CountTraitsOnDino）
    void RunPrecheckJob(Job& j)
    {
        AShooterPlayerController* pc_pk = FindPlayer(j.player);
        if (pc_pk == nullptr) { MailboxAdd(L"FAILED: player not found: " + j.player, true); return; }
        APrimalDinoCharacter* dn_pk = nullptr;
        if (j.id1 != 0)
        {
            //  traitfix8f（条一）：显式给了非零 ID（id:5 / id:5:6 / id:5:0）而 FindDinoById 查无此龙
            //   ⇒ 本单明确失败，绝不回退最近恐龙（复验 8e 真缺陷 1：原来 dn_pk 为空就接着走
            //   NearestDino，管理员拿到的是另一只龙的预检结果）。只有没带显式 ID（j.id1==0，
            //   即 `id:` 精确空值或命令不带 id）才走最近恐龙 —— 该路径行为逐字不变。
            dn_pk = FindDinoById(j.id1, j.id2);   // 回调里解析好的 id:<id1>:<id2>
            if (dn_pk == nullptr)
            {
                MailboxAdd(L"FAILED: 指定的 DinoID " + std::to_wstring(j.id1) + L":" +
                           std::to_wstring(j.id2) + L" 没找到（不会改用最近的龙）", true);
                return;
            }
        }
        else
        {
            dn_pk = NearestDino(pc_pk, g_cfg.near_radius);
        }
        if (dn_pk == nullptr) { MailboxAdd(L"FAILED: no dino near that player", true); return; }
        UGeneTraitDefinitions* defs_pk = TraitDefs();
        if (defs_pk == nullptr) { MailboxAdd(L"FAILED: no PrimalGameData", true); return; }
        const std::string ta_pk = AsaApi::Tools::Utf8Encode(j.trait);
        FString fr_pk;
        const bool can_pk = defs_pk->GeneTraits_CanTraitBeAdded(dn_pk, FName(ta_pk.c_str()), &fr_pk, false);
        const int have_pk = defs_pk->GeneTraits_GetCountOfGeneTraitStacksThisCreatureHas(
                                dn_pk, FName(ta_pk.c_str()));
        const int max_pk = defs_pk->GeneTraits_GetMaxAllowedTraitsForThisCreature(dn_pk);
        const int all_pk = CountTraitsOnDino(dn_pk);                                   // 这条龙现在一共几条词条
        const std::wstring line = L"precheck=" + std::wstring(can_pk ? L"OK" : L"NO")
                  + L"  dino=" + DinoNameOnly(dn_pk) + L" (" + std::to_wstring(dn_pk->DinoID1Field())
                  + L":" + std::to_wstring(dn_pk->DinoID2Field()) + L")"
                  + L"  trait=" + j.trait + L"[" + std::to_wstring(j.tier) + L"]"
                  + L"  stacks=" + std::to_wstring(have_pk) + L"/max_total=" + std::to_wstring(max_pk)
                  + L"  traits=" + std::to_wstring(all_pk) + L"  reason=" + (can_pk ? std::wstring(L"-") : std::wstring(*fr_pk));
        MailboxAdd(line, !can_pk);   // 查询本身成功 ⇒ info；引擎说加不上 ⇒ warn
    }

    // kind=16：`Trait 推商店数据` 的执行体 —— 原分支的 FindPlayer / GetEOSId 段逐行搬入
    void RunPushShopJob(Job& j)
    {
        AShooterPlayerController* pc_p = FindPlayer(j.player);
        if (pc_p == nullptr) { MailboxAdd(L"FAILED: player not found: " + j.player, true); return; }
        const std::wstring eos_p(*pc_p->GetEOSId());
        { std::lock_guard<std::mutex> lk(g_push_mu); g_force_push_left[eos_p] = 3; }      // 无视去重，连推 3 次（≈6 秒）⇒ 新面板必然接住
        g_shop_push_last = 0;              // 下一个 tick 立刻推，不等 2 秒周期
        Log::GetLog()->info("[ZeroARKTrait] client asked for shop data: {} (force push x3)", AsaApi::Tools::Utf8Encode(j.player));
        MailboxAdd(L"OK: pushing shop data to " + j.player + L" x3", false);
    }

    // kind=17：`Trait 查点数` 被搬进队列的那两种分支的执行体
    //   op=1：file 模式参数不是 32 位 hex ⇒ 要 FindPlayer 把角色名翻译成 EOS（引擎调用）
    //   op=2：db 模式 ⇒ FetchPointsFromDb 真连数据库（内部自带退避闸 + DbBackoffMark）
    void RunPointsQueryJob(Job& j)
    {
        if (j.op == 1)
        {
            // 原 3777-3783 行逐行搬入：不是 32 位 EOS 就当角色名 ⇒ 经在线玩家映射出 EOS
            AShooterPlayerController* pc_n = FindPlayer(j.player);
            if (pc_n != nullptr)
            {
                FString e0 = pc_n->GetEOSId();
                const std::wstring key = std::wstring(*e0);
                //  traitfix8b（4）/ traitfix8c（1）：先取值再判读失败标记 —— 取值本身会触发重读，
                //   先判后取会把"这次重读刚失败"漏成 OK（复验 §4-1）
                const int ptsNow = FilePointsOf(key);
                if (FilePointsReadFailed())
                    MailboxAdd(L"ERR: 读 ZeroARKTrait-points.txt 失败（已保留旧表）- 旧表 file points = " +
                               std::to_wstring(ptsNow), true);
                else
                    MailboxAdd(L"OK: file points = " + std::to_wstring(ptsNow) + L"  (ZeroARKTrait-points.txt)", false);
            }
            else
            {
                MailboxAdd(L"ERR: 既不是 32 位 EOS，也不是在线玩家名：" + j.player, true);
            }
            return;
        }
        // op=2：db 模式（原 3786-3792 行逐行搬入）
        if (!DbBackoffOpen())   // 线程修复（第二轮）：退避期内根本不尝试连接
        {
            MailboxAdd(L"ERR: 数据库正在退避，稍后再试", true);
            return;
        }
        int pts = 0;
        // 绕过缓存直查一次
        { std::lock_guard<std::mutex> lock(g_db_mu); g_db_points_cache.erase(j.player); }
        if (FetchPointsFromDb(j.player, pts))
            MailboxAdd(L"OK: db points = " + std::to_wstring(pts) + L"  (" + g_db_host + L"/" + g_db_name + L"." + g_db_table + L"." + g_db_val + L")", false);
        else
            MailboxAdd(L"ERR: db read failed（看 ArkApi 日志里的 db connect/query failed 行；mode=" + g_shop_points_mode + L"）", true);
    }

    // kind=18：`Trait 设点数 / 加点 / 删点数` db 模式的执行体
    //   op=1=设点数 2=加点 3=删点数 —— 原 3729-3754 / 3808-3818 行逐行搬入，
    //   并接上现成的退避闸：DbBackoffOpen 不过就不连接；连接/执行失败 DbBackoffMark 标记。
    void RunPointsUpdateJob(Job& j)
    {
        const std::wstring& eos = j.player;
        const int n = j.points;
        const bool isAdd = (j.op == 2);
        const bool isDel = (j.op == 3);

        //  traitfix8b（3）：拼 SQL 前先校验 EOS 形态 —— 带引号/字母的串原样进 DELETE/INSERT
        //   会造成语法错甚至语义错；不合法直接拒绝并说明格式（与缓存点数 ：3074 的口径一致）。
        //   在这里（执行体入口）挡一道，下面 isDel 的 DELETE 与 isAdd/isDel 的 INSERT 全覆盖。
        if (!IsEosId(eos))
        {
            MailboxAdd(L"ERR: EOS ID 必须是 32 位十六进制（0-9 a-f A-F），收到的是 [" + eos +
                       L"]，本条未执行", true);
            AuditLog(L"点数命令拒绝（EOS 格式非法） | 收到=" + eos + L" | op=" + std::to_wstring(j.op));
            return;
        }

        if (!DbBackoffOpen())   // 线程修复（第二轮）：这条路径原来没有退避闸 —— 连不上会白卡 5 秒
        {
            MailboxAdd(L"ERR: 数据库正在退避，稍后再试", true);
            return;
        }

        minimysql::Conn c;
        std::string e0;
        if (!g_db_table_ready) { std::string e1; if (EnsureDbTable(e1)) g_db_table_ready = true; }
        if (!c.Open(Narrow(g_db_host), g_db_port, Narrow(g_db_user), Narrow(g_db_pass), Narrow(g_db_name), e0))
        {
            DbBackoffMark();
            MailboxAdd(L"ERR: db connect failed: " + AsaApi::Tools::Utf8Decode(e0), true);
            return;
        }
        if (isDel)
        {
            std::string e2;
            if (!c.Exec("DELETE FROM `" + Narrow(g_db_table) + "` WHERE `" + Narrow(g_db_key) + "`='" + Narrow(eos) + "'", e2))
            { c.Close(); DbBackoffMark(); MailboxAdd(L"ERR: " + AsaApi::Tools::Utf8Decode(e2), true); return; }
            c.Close();
            { std::lock_guard<std::mutex> lock(g_db_mu); g_db_points_cache.erase(eos); }
            MailboxAdd(L"OK: deleted points row for " + eos, false);
            return;
        }
        const std::string tbl = Narrow(g_db_table), key = Narrow(g_db_key), val = Narrow(g_db_val);
        const std::string eosN = Narrow(eos);
        std::string e2;
        //  t795u（DB-7）：db 模式管理员改点数原来对负数【不设防】——
        //   设点数 n<0 直接 `val = n`，加点 n<0 走 `INSERT … ON DUPLICATE KEY UPDATE val = val + n`
        //   （无条件），实测 `addpoints <EOS> -99999` 把 700 扣成 -99299（t761u DB-7）。
        //   file 模式同一命令由 FilePointsAdd 的 0..INT_MAX 闸拒绝 ⇒ 两模式口径不一致。
        //   现在与 file 模式同口径：结果会 < 0 一律拒绝、余额不动。
        //   扣点（加点 n<0）沿用 ChargePoints（db 购买扣费）那套现成写法：
        //     ① 写前先查余额（ParseBalanceInt，读不到/异常/不够 ⇒ 不发 UPDATE）；
        //     ② 真正扣减 = 原子条件 UPDATE `val = val - d WHERE key = ? AND val >= d`，
        //        凭 affected rows 判定（UiDbAffected：0=未生效 1=成功 >1=待人工）；
        //        预查只给出拒绝理由，不负责把关（不是先读后写）。
        if (!isAdd && n < 0)
        {
            c.Close();
            MailboxAdd(L"ERR: 设点数不能为负（收到 " + std::to_wstring(n) +
                       L"），未写入，余额不变（db mode；与 file mode 同口径）", true);
            AuditLog(L"点数命令拒绝（设点数为负） | eos=" + eos + L" | n=" + std::to_wstring(n));
            return;
        }
        if (isAdd && n < 0)
        {
            const long long d = -(long long)n;   // n 可为 INT_MIN ⇒ 用宽整数取反
            const std::string dS = std::to_string(d);
            const std::wstring dW = std::to_wstring(d);
            std::string raw, eq;
            int have = 0;
            if (!c.QueryOne("SELECT `" + val + "` FROM `" + tbl + "` WHERE `" + key + "`='" + eosN + "' LIMIT 1", raw, eq))
            {
                c.Close();
                if (eq == "no rows")
                {
                    //  没有这行 = 余额 0（file 模式缺键同样按 0 算 ⇒ 0 - d < 0 拒绝）；扣点绝不建负数行
                    MailboxAdd(L"ERR: 点数不足（现有 0，无该玩家点数行；要扣 " + dW +
                               L"），未扣点，余额不变（db mode）", true);
                    AuditLog(L"点数命令拒绝（扣点：无点数行） | eos=" + eos + L" | n=" + std::to_wstring(n));
                    return;
                }
                if (eq.compare(0, 13, "server error:") != 0) DbBackoffMark();
                MailboxAdd(L"ERR: 扣点前查余额失败（" + AsaApi::Tools::Utf8Decode(eq) + L"），未发扣点 UPDATE，余额不变", true);
                return;
            }
            if (!ParseBalanceInt(raw, &have))
            {
                c.Close();
                MailboxAdd(L"ERR: 扣点前读到的余额值异常 [" + AsaApi::Tools::Utf8Decode(raw) +
                           L"]（不是 0..INT_MAX 的整数），未扣点，请人工核对", true);
                AuditLog(L"点数命令拒绝（扣点：余额值异常） | eos=" + eos + L" | raw=" + AsaApi::Tools::Utf8Decode(raw));
                return;
            }
            if ((long long)have < d)
            {
                c.Close();
                MailboxAdd(L"ERR: 点数不足（现有 " + std::to_wstring(have) + L"，要扣 " + dW +
                           L"），未扣点，余额不变（db mode；与 file mode 同口径）", true);
                AuditLog(L"点数命令拒绝（扣点：余额不足） | eos=" + eos + L" | have=" + std::to_wstring(have) +
                         L" | n=" + std::to_wstring(n));
                return;
            }
            unsigned long long affected = 0;
            const std::string upd = "UPDATE `" + tbl + "` SET `" + val + "` = `" + val + "` - " + dS +
                                    " WHERE `" + key + "`='" + eosN + "' AND `" + val + "` >= " + dS;
            if (!c.Exec(upd, affected, e2))
            {
                c.Close();
                DbBackoffMark();
                MailboxAdd(DbErrMeansNotCommitted(e2)
                               ? (L"ERR: 扣点未提交: " + AsaApi::Tools::Utf8Decode(e2))
                               : (L"ERR: 扣点提交结果不明（" + AsaApi::Tools::Utf8Decode(e2) + L"），先 `Trait 查点数` 核对，勿直接重发"),
                           true);
                return;
            }
            c.Close();
            { std::lock_guard<std::mutex> lock(g_db_mu); g_db_points_cache.erase(eos); }
            const UiDbAffected::Kind kind = UiDbAffected::Classify(affected);
            if (kind != UiDbAffected::Kind::One)
            {
                Log::GetLog()->warn("[ZeroARKTrait] admin addpoints db affected={} (expected 1) eos={} -{}",
                                    affected, AsaApi::Tools::Utf8Encode(eos), d);
                MailboxAdd(kind == UiDbAffected::Kind::Zero
                               ? (L"ERR: 扣点未生效（余额不足或刚被并发改动；扣前读到 " + std::to_wstring(have) + L"），余额不变")
                               : (L"ERR: 扣点影响了 " + std::to_wstring(affected) + L" 行（预期 1），请人工核对"),
                           true);
                return;
            }
            Log::GetLog()->info("[ZeroARKTrait] admin addpoints(db) eos={} -{} (had {}) affected=1",
                                AsaApi::Tools::Utf8Encode(eos), d, have);
            int nowD = 0;
            if (FetchPointsFromDb(eos, nowD, false))
                MailboxAdd(L"OK: added " + std::to_wstring(n) + L" → now " + std::to_wstring(nowD), false);
            else
                MailboxAdd(L"OK: deducted " + dW + L"（affected=1；但回读失败，看日志）", true);
            return;
        }
        std::string sql;
        if (isAdd)
            sql = "INSERT INTO `" + tbl + "` (`" + key + "`, `" + val + "`) VALUES ('" + eosN + "', " + std::to_string(n)
                + ") ON DUPLICATE KEY UPDATE `" + val + "` = `" + val + "` + " + std::to_string(n);
        else
            sql = "INSERT INTO `" + tbl + "` (`" + key + "`, `" + val + "`) VALUES ('" + eosN + "', " + std::to_string(n)
                + ") ON DUPLICATE KEY UPDATE `" + val + "` = " + std::to_string(n);
        if (!c.Exec(sql, e2)) { c.Close(); DbBackoffMark(); MailboxAdd(L"ERR: " + AsaApi::Tools::Utf8Decode(e2), true); return; }
        c.Close();
        { std::lock_guard<std::mutex> lock(g_db_mu); g_db_points_cache.erase(eos); }
        int now = 0;
        if (FetchPointsFromDb(eos, now))
            MailboxAdd((isAdd ? L"OK: added " : L"OK: set to ") + std::to_wstring(n) + L" → now " + std::to_wstring(now), false);
        else
            MailboxAdd(L"OK: written（但回读失败，看日志）", true);
    }

    // kind=19：`Trait 查折扣` 的执行体 —— 原回调分支（改动前 4043-4054 行）逐行搬入：
    //   PermGroups 要调 Permissions 插件的函数指针（内部连它的数据库）⇒ 只能在游戏线程。
    //   原 reply 原文进信箱，字段与顺序逐字保留（变的只是送达渠道）。
    void RunDiscountJob(Job& j)
    {
        std::vector<std::wstring> gs = PermGroups(j.player);      // 直查一次（不走 30 秒缓存）
        std::wstring glist;
        for (size_t i = 0; i < gs.size(); ++i) { if (i) glist += L","; glist += gs[i]; }
        const float disc = DiscountFor(gs);
        const int p800 = ComputePriceWith(L"嗜血", 0, L"", gs);  // 样例：嗜血 1 级（基础价 800）
                                                                 // 用同一份直查的组算 ⇒ 和左边那栏同源
        MailboxAdd(L"groups=[" + (glist.empty() ? std::wstring(L"无") : glist) + L"]"
                 + L"  discount=" + std::to_wstring((int)disc) + L"%"
                 + L"  mode=" + g_shop_discount_mode
                 + L"  perm_ok=" + ((g_perm_groups != nullptr) ? L"1" : L"0")
                 + L"  prices=" + std::to_wstring(g_shop_discount_table.size())
                 + L"  嗜血1级=" + ((p800 < 0) ? std::wstring(L"未定价") : std::to_wstring(p800)),
                 false);
    }

    // kind=20：`Trait 提示`（op=1）与 `Trait 数据`（op=2）的执行体 ——
    //   原两分支的 FindPlayer / Say 段逐行搬入；#ZS| 前缀仍在这里拼（与原文一致）。
    void RunSayJob(Job& j)
    {
        AShooterPlayerController* pc_s = FindPlayer(j.player);
        if (pc_s == nullptr) { MailboxAdd(L"找不到玩家：" + j.player, true); return; }
        if (j.op == 2) Say(pc_s, L"#ZS|" + j.text);
        else SayRich(pc_s, j.text); // privileged command supplies trusted rich text; caller must escape user fields
        MailboxAdd((j.op == 2) ? (L"OK: pushed to " + j.player) : (L"OK: said to " + j.player), false);
    }

    //  traitfix4（R-06）：恐龙归属判定 —— 抽成公共函数，plugin / bot 两条路径共用同一份逻辑
    //   原来这段判定只写在 PluginBuyCore 里（按 id/引用拿到龙之后），charge_mode=bot 路径
    //   直接入队、完全跳过归属校验 ⇒ 玩家能对着别人/野生的龙下单，机器人按单发货。
    //   机器人消费端源码不在本机 ⇒ 插件侧必须自己把关。
    //   strict 参数：
    //     strict=true  （bot/none 路径）：判定不出来（玩家不在线/字段读不到/目标不在/野生）一律 false
    //     strict=false （plugin 路径）：保持 2026-10-01 以来的既有行为一个字不变 ——
    //                  仅"玩家队伍读得到 且（龙是野生 或 两边队伍不一致）"才 false；
    //                  玩家队伍读不到（myT==0）时放行（老口径：拿不到就退化成只查驯服）
    bool DinoOwnedByPlayer(AShooterPlayerController* pc, APrimalDinoCharacter* dino, bool strict)
    {
        if (pc == nullptr || dino == nullptr) return false;
        const int myT = pc->TargetingTeamField();
        const int dinT = dino->TamingTeamIDField();
        if (myT == 0) return !strict;          // 玩家队伍读不到：plugin 放行（老行为）/ bot 拒绝
        return (dinT != 0 && dinT == myT);     // 龙 must 是已驯服且同队
    }

    // 原 EnqueueBuyReq 的 charge_mode=plugin 分支（改动前 3640-3767 行）整体搬到这里 —— 逐字未动：
    //   FindPlayer / GetEOSId / ComputePrice（内部可能连数据库，带 30 秒缓存与退避兜底）/
    //   引擎预检 / 入队待扣费单（kind=1，need_charge=true）。
    //   调用方：① EnqueueBuyReq 本体（聊天入口 AddChatCommand 跑在游戏线程，照旧同步走 —— 行为不变）
    //           ② RunBuyJob（kind=21，控制台/RCON 的 `Trait 买`，异步）
    // 返回空串 = 已入队待扣费；否则是给玩家的失败原因。
    std::wstring PluginBuyCore(const std::wstring& player, const std::wstring& trait, int tier,
                               const std::wstring& dino, const std::wstring& species = L"",
                               unsigned int id1 = 0, unsigned int id2 = 0,
                               APrimalDinoCharacter* dinoPtr = nullptr, std::wstring* chatError = nullptr, AShooterPlayerController* authenticatedPc = nullptr)
    {
        if (chatError) chatError->clear();
        if (player.empty()) return L"读不到你的玩家名";
        if (trait.empty()) return L"词条名不对";
        if (tier < 0 || tier > 2) return L"层级只能是 0/1/2";
        AShooterPlayerController* pcBuy = authenticatedPc;
        std::wstring eos;
        if (pcBuy != nullptr) { FString e0 = pcBuy->GetEOSId(); eos = std::wstring(*e0); }
        if (eos.empty()) { if (chatError) *chatError = Msg(L"notify_offline", L"-", ChatSafeValue(DisplayTraitName(trait))); return Msg(L"notify_offline", L"-", DisplayTraitName(trait)); }
        const auto buyerPlayerDataId=UiCurrentPlayerDataId(pcBuy);
        if(!buyerPlayerDataId)return Msg(L"PurchaseUnavailableText");
        std::wstring effectiveBp = species;
        if (effectiveBp.empty())
        {
            APrimalDinoCharacter* bpDino = (dinoPtr != nullptr) ? dinoPtr : ((id1 != 0) ? FindDinoById(id1, id2) : nullptr);
            if (bpDino != nullptr) effectiveBp = DinoBlueprint(bpDino);
        }
        if (effectiveBp.empty())
        {
            const std::wstring err = Msg(L"pre_no_dino");
            if (chatError) *chatError = err;
            return err;
        }
        const int cost = ComputePrice(trait, tier, effectiveBp, eos);
        if (cost == -2) { if (chatError) *chatError = Msg(L"trait_no_species", ChatSafeValue(DisplayTraitName(trait))); return Msg(L"trait_no_species", DisplayTraitName(trait)); }
        if (cost < 0) { if (chatError) *chatError = Msg(L"trait_no_price", ChatSafeValue(DisplayTraitName(trait))); return Msg(L"trait_no_price", DisplayTraitName(trait)); }

        //  v1.23.2（B）：下单前预检—— 引擎先说"能不能加"，能加才扣钱
        //   为什么：老代码只有"扣钱 → 发货失败 → 再退费"这条路 ⇒ 玩家在面板上是
        //   「点一次没反应、扣了又退」，审计里刷 `失败:Adding this trait would exceed max
        //   stack limit`（2026-09-26 19:18-19:20 真机）—— 看着就像"一直在给同一只龙加词条"
        //   ⇒ 现在这几种情况一分钱不扣 + 直接把原因回给玩家 + 下次推数据时带到面板：
        //     ① 引擎说加不上（词条堆叠已满 / 该物种不支持 / 其它）
        //     ② 同一玩家+同一只龙+同一条词条 还有已扣费没发货的单（面板连点两下）
        //   代价：预检通过那一瞬间被别人抢先加满 ⇒ 还是走老路（扣了再退） 钱不会丢
        //    老命令 `Trait 买 <玩家> <词条>`（聊天/机器人）没带 ID ⇒ 这里现取"选定的那只 / 最近的"
        //  traitfix8c（2）：预检通过与否由下面这个块决定；通过时是否已原子预占由 preReserved 带出
        bool preReserved = false;
        {
            std::wstring why;
            std::wstring safeWhy;
            APrimalDinoCharacter* pre = nullptr;
            int have_all = -1, max_all_pre = -1;   // 词条总数 / 上限（拒绝时给玩家看）
            // 带 id 的（= 面板单）不许退化到"最近的龙"——
            //   解析不到那只龙就直接拒（不然钱按 A 龙收、货发到 B 龙）
            const bool noFallback = (dinoPtr != nullptr) || (id1 != 0);
            if (dinoPtr != nullptr)        pre = dinoPtr;
            else if (id1 != 0)             pre = FindDinoById(id1, id2);
            //  ★ 2026-10-01 归属检查：无论按 id 还是按引用拿到的龙，都必须属于【自己队伍】
            //   （面板的"我的龙"列表虽标记了 mine，但没过滤 ⇒ 玩家能选到别人的龙再下单；
            //     也不许把词条加到野生龙上）
            //  traitfix4（R-06）：判定抽成公共函数 DinoOwnedByPlayer（strict=false = 老口径，
            //   plugin 路径行为一个字不变）；bot/none 路径在 EnqueueBuyReq 里以 strict=true 调用
            if (pre != nullptr && pcBuy != nullptr)
            {
                if (!DinoOwnedByPlayer(pcBuy, pre, true)) pre = nullptr;
            }
            if (pre == nullptr && pcBuy != nullptr && !noFallback)
            {
                DinoRef selPre;
                const std::wstring mePre = std::wstring(*AsaApi::GetApiUtils().GetSteamName(pcBuy));
                if (GetSelection(mePre, selPre) && selPre.id1 != 0) pre = FindDinoById(selPre.id1, selPre.id2);
                //  ★ 2026-10-01 删掉 `NearestDino` 兜底：它只按【距离】猜一只，
                //   既不检查归属也不检查驯服 ⇒ 实测把词条加到了【野生三角龙】身上
                //   （玩家："我没有驯服的三角龙，你怎么加上的"）。
                //   现在：没有 id、也没在面板上选中 ⇒ 一律拒绝，让玩家明确指定。
            }
            if (pre && !DinoOwnedByPlayer(pcBuy,pre,true)) pre=nullptr;
            if (pre == nullptr)
            {
                why = Msg(L"pre_no_dino");
            }
            else
            {
                const unsigned int actual1=pre->DinoID1Field(), actual2=pre->DinoID2Field();
                bool duplicate=false;
                if(!actual1 || FindUniqueUiDino(actual1,actual2,duplicate)!=pre || duplicate)
                    why=Msg(L"pre_no_dino");
                else {id1=actual1;id2=actual2;}
                UGeneTraitDefinitions* defsPre = TraitDefs();
                if (why.empty() && defsPre != nullptr)
                {
                    FString reason;
                    const std::string ta = AsaApi::Tools::Utf8Encode(trait);
                    if (!defsPre->GeneTraits_CanTraitBeAdded(pre, FName(ta.c_str()), &reason, false))
                    {
                        const std::wstring eng(*reason);
                        if (ContainsI(eng, L"max stack"))
                            { why = Msg(L"pre_stack_full", DisplayTraitName(trait)); safeWhy = Msg(L"pre_stack_full", ChatSafeValue(DisplayTraitName(trait))); }
                        else if (eng.empty())
                        {
                            // 引擎对"词条总数已满 / 该物种不支持"不给原因
                            //   ⇒ 自己数一遍，把能照着做的结论给玩家 （面板单会走 Say 直接显示）
                            have_all = CountTraitsOnDino(pre);
                            max_all_pre = defsPre->GeneTraits_GetMaxAllowedTraitsForThisCreature(pre);
                            // 下面这几句原来硬编码中文 ⇒ 改用消息键（跟着 msg_lang 走）
                            if (max_all_pre > 0 && have_all >= max_all_pre)
                                why = Msg(L"pre_trait_full", std::to_wstring(have_all), std::to_wstring(max_all_pre));
                            else
                                why = Msg(L"pre_engine_no_reason", std::to_wstring(have_all), std::to_wstring(max_all_pre));
                        }
                        else
                            { why = Msg(L"pre_engine_reason", eng); safeWhy = Msg(L"pre_engine_reason", ChatSafeValue(eng)); }
                    }
                }
                if (why.empty())
                {
                    const unsigned int k2 = (id2 != 0) ? id2 : pre->DinoID2Field();
                    const std::wstring pk = PendingKey(eos, trait, pre->DinoID1Field(), k2);
                    //  traitfix8c（2）：占位从"扣费时 ++"提前到【预检准入时原子预占】——
                    //   8b 的"扣费入口再查一次"挡不住"两单都在下一 Tick 前入队"的面板双击：
                    //   第一单在自己的 Tick 里 扣费→发货→放占位 一气呵成，第二单到扣费口时
                    //   占位已经清了 ⇒ 照样双扣双发（复验 §7 的时序）。现在同一把 g_push_mu 里
                    //   "查 + emplace"一步完成：已存在 ⇒ 命中即拒（pre_pending，文案不变）；
                    //   不存在 ⇒ 占住，扣费失败/入队失败立刻释放，发货/退款终态仍由既有
                    //   DecrementPendingCharge 递减（占位键与 jj.id1/jj.id2 一致的前提：
                    //   id1!=0 时 pre 就是 FindDinoById(id1,id2) 找到的那只，字段同源）。
                    //   id1==0 的理论路径（调用方只给 dinoPtr 不给 id，现无调用方）占位键对不上
                    //   jj ⇒ 保持被动查不放占位（已知边界，报告有记）。
                    if (id1 != 0)
                    {
                        std::lock_guard<std::mutex> lk(g_push_mu);
                        std::map<std::wstring, int>::iterator itP = g_pending_charge.find(pk);
                        if (itP != g_pending_charge.end() && itP->second > 0)
                            why = Msg(L"pre_pending");
                        else
                        {
                            ++g_pending_charge[pk];
                            preReserved = true;
                        }
                    }
                    else
                    {
                        int pendingNow = 0;
                        { std::lock_guard<std::mutex> lk(g_push_mu); pendingNow = g_pending_charge[pk]; }
                        if (pendingNow > 0)
                            why = Msg(L"pre_pending");
                    }
                }
            }
            if (!why.empty())
            {
                SetPendingError(eos, why);   // 下次推商店数据时搭 ||ERR| 回面板
                AuditLog(L"下单预检拒绝 | 玩家=" + player + L" | 词条=" + trait + L"[" +
                         std::to_wstring(tier) + L"] | 龙=" + dino + L" | 原因=" + why);
                Log::GetLog()->info("[ZeroARKTrait] pre-check REJECT player={} trait={} tier={} dino={} traits={}/{} reason={}",
                                    AsaApi::Tools::Utf8Encode(player), AsaApi::Tools::Utf8Encode(trait),
                                    tier, AsaApi::Tools::Utf8Encode(dino), have_all, max_all_pre,
                                    AsaApi::Tools::Utf8Encode(why));
                if (chatError) *chatError = Msg(L"buy_fail", safeWhy.empty() ? why : safeWhy);
                return Msg(L"buy_fail", why);
            }
        }

        //  线程修复（问题四）：回调线程不再同步连数据库（原 3370 行扣点 / 3404 行写流水都在
        //   这里同步做，数据库慢时把聊天/控制台回调拖住）⇒ 现在只把"待扣费"的单入队，
        //   扣点 + 占位 + 流水 + 审计全部挪到 Tick（游戏线程）的 PluginChargeInTick 里做。
        //   扣费失败时玩家会收到异步回执（聊天 NotifyLater + 面板 ||ERR|），文案与旧版一致。
        Job jj;
        jj.kind = 1;                       // 加词条（带订单号 ⇒ 走审计与"结果必推"那条路）
        jj.player = player;
        jj.trait = trait;
        jj.tier = tier;
        jj.eos = eos;          // Tick 里扣费用（发货失败也好退费）
        jj.buyerPlayerDataId=buyerPlayerDataId;jj.buyerController=pcBuy;
        jj.cost = cost;        //  v1.20.2（>0 且 need_charge ⇒ Tick 里先扣再发）
        jj.need_charge = true; // 线程修复：标记"还没扣钱"
        //  v1.23.2（A）：两个 flag 一个都不能少 —— 它们才是"按 ID 发货"的开关
        if (id1 != 0) {
            jj.id1 = id1; jj.id2 = id2;
            jj.by_id = true;
            jj.by_name = false;
        }
        // Exact target is reserved before any legacy debit can start.
        jj.order=NewOrderId();jj.targetGuardOwner=AsaApi::Tools::Utf8Encode(jj.order);jj.targetGuardKind="LEGACY";
        if(jj.order.empty()||jj.targetGuardOwner.empty()||!UiTargetAdmissionTable().Reserve(jj.id1,jj.id2,jj.targetGuardOwner)) {
            if(preReserved)DecrementPendingCharge(jj);return Msg(L"PurchaseBusyText");
        }
        TargetGuardJournal::TargetRecord legacyGuard;legacyGuard.owner=jj.targetGuardOwner;legacyGuard.kind="LEGACY";
        legacyGuard.id1=jj.id1;legacyGuard.id2=jj.id2;legacyGuard.state="HELD";
        const auto guardAdmission=UiTargetGuard().BeginTarget(legacyGuard);
        if(guardAdmission!=TargetGuardJournal::TargetResult::Ok) {
            UiTargetAdmissionTable().Release(jj.id1,jj.id2,jj.targetGuardOwner);
            if(preReserved)DecrementPendingCharge(jj);
            return Msg(guardAdmission==TargetGuardJournal::TargetResult::Busy?L"PurchaseBusyText":L"PurchaseUnavailableText");
        }
        //  traitfix8c（2）：预检准入时已原子预占 ⇒ 带标记到扣费口（那里只挡别人、不再重复 ++）
        jj.pre_reserved = preReserved;
        std::wstring qerr;
        if (!EnqueueJob(jj, &qerr))
        {
            //  traitfix4（R-14）：队列已满 ⇒ 拒单 + 审计 + 面板错误提示。
            //   此单还没扣钱（扣费在 Tick 的 PluginChargeInTick）⇒ 无退款问题。
            //  traitfix8c（2）：预占过就立刻放掉（占位泄漏 = 玩家这个词条+这只龙买不了第二单）
            CloseJobTargetGuard(jj,true); // queue rejected before debit
            if (preReserved)
                DecrementPendingCharge(jj);
            SetPendingError(eos, qerr);   // 下次推商店数据时搭 ||ERR| 回面板
            AuditLog(L"下单拒绝（队列已满） | 玩家=" + player + L" | 词条=" + trait + L"[" +
                     std::to_wstring(tier) + L"] | 龙=" + dino + L" | " + qerr);
            Log::GetLog()->warn("[ZeroARKTrait] plugin-buy REJECTED (queue full): player={} trait={} tier={} max={}",
                                AsaApi::Tools::Utf8Encode(player), AsaApi::Tools::Utf8Encode(trait), tier,
                                g_cfg.queue_max);
            return qerr;
        }
        Log::GetLog()->info("[ZeroARKTrait] plugin-buy queued (charge deferred to tick): player={} trait={} tier={} cost={} mode={}",
                            AsaApi::Tools::Utf8Encode(player), AsaApi::Tools::Utf8Encode(trait), tier, cost,
                            AsaApi::Tools::Utf8Encode(g_shop_points_mode));
        return L"";
    }

    // kind=21：控制台/RCON `Trait 买`（charge_mode=plugin）的执行体 ——
    //   ① 原回调里的恐龙解析段（改动前 4365-4419 行：FindPlayer / FindDinoById /
    //      GetSelection / NearestDino）逐行搬入；② 再走 PluginBuyCore（= 原 EnqueueBuyReq 的
    //      plugin 分支）。算价 → 预检 → 入队待扣费单（kind=1，need_charge）的顺序、
    //      预检的"同玩家+同龙+同词条"去重、扣费时机（PluginChargeInTick）全部与原来一致。
    //   结果（成功/失败原因）写进结果信箱，用 `Trait 结果` 取走；面板单的失败原因照旧 Say 给玩家。
    void RunBuyJob(Job& j)
    {
        AShooterPlayerController* pc_c = FindUniquePurchasePlayer(j.player);
        std::wstring dino_c, species_c, bp_c;
        unsigned int sid1_c = 0, sid2_c = 0;
        const std::wstring idTok = j.text;   // 显式带了 id 的原串（面板拼的，可能带千位分隔符）
        // 命令里显式带了 id 就绝不许再退化 —— 不然又是"看着成功、货给错龙"
        //   ① `id:0:0`（面板没把龙 ID 带上）② id 非 0 但 FindDinoById 找不到那只龙
        //   ⇒ 两种都直接拒 + 写审计 + 回明确的错，绝不悄悄发给"最近那只"
        if (!idTok.empty())
        {
            APrimalDinoCharacter* dn_id = (j.id1 != 0) ? FindDinoById(j.id1, j.id2) : nullptr;
            if (dn_id != nullptr)
            {
                dino_c = DinoNameOnly(dn_id);
                bp_c = DinoBlueprint(dn_id);
                species_c = DinoSpeciesDisplay(dn_id, bp_c);
                sid1_c = dn_id->DinoID1Field();
                sid2_c = dn_id->DinoID2Field();
            }
            else
            {
                const std::wstring why_id = (j.id1 == 0)
                    ? Msg(L"pre_id_missing", idTok)
                    : Msg(L"pre_dino_gone", std::to_wstring(j.id1), std::to_wstring(j.id2));
                Log::GetLog()->info("[ZeroARKTrait] BUY explicit-id REJECT idTok={} want={}:{} player={}",
                                    AsaApi::Tools::Utf8Encode(idTok), j.id1, j.id2, AsaApi::Tools::Utf8Encode(j.player));
                AuditLog(L"下单拒绝（显式 id） | 玩家=" + j.player + L" | 词条=" + j.trait + L"[" +
                         std::to_wstring(j.tier) + L"] | " + why_id);
                // 面板单（带 `id:`）走控制台回执 ⇒ `reply` 玩家屏幕上看不到
                //   ⇒ 另外把原因塞进下次推商店数据的 `||ERR|` 段带出去（保留以便以后接；但资产扫描
                //     _modassets_dig_A/B 确认客户端 mod 当前**无消费者** —— 玩家看到的拒单原因走下面那行 Say 的聊天回执）
                if (pc_c != nullptr)
                {
                    FString e0 = pc_c->GetEOSId();
                    SetPendingError(std::wstring(*e0), why_id);
                }
                // 面板单（带 `id:`）走控制台回执 ⇒ `reply` 玩家屏幕上看不到
                //   ⇒ 把原因直接发到玩家屏幕上
                if (pc_c != nullptr) {
                    const std::wstring raw = Msg(L"buy_fail", why_id);
                    const std::wstring safeWhy = (j.id1 == 0) ? Msg(L"pre_id_missing", ChatSafeValue(idTok)) : Msg(L"pre_dino_gone", std::to_wstring(j.id1), std::to_wstring(j.id2));
                    SayRich(pc_c, Msg(L"buy_fail", safeWhy), &raw);
                }
                MailboxAdd(L"ERR: " + why_id, true);
                return;
            }
        }
        else if (pc_c != nullptr)
        {
            const std::wstring me_c = std::wstring(*AsaApi::GetApiUtils().GetSteamName(pc_c));
            DinoRef sel_c;
            if (GetSelection(me_c, sel_c) && sel_c.id1 != 0)
            {
                dino_c = sel_c.name; species_c = sel_c.species; bp_c = sel_c.blueprint; sid1_c = sel_c.id1; sid2_c = sel_c.id2;
                if (bp_c.empty())
                {
                    APrimalDinoCharacter* dn_s = FindDinoById(sel_c.id1, sel_c.id2);
                    if (dn_s != nullptr)
                    {
                        dino_c = DinoNameOnly(dn_s);
                        bp_c = DinoBlueprint(dn_s);
                        species_c = DinoSpeciesDisplay(dn_s, bp_c);
                    }
                }
            }
            else
            {
                APrimalDinoCharacter* dn_c = NearestDino(pc_c, g_cfg.near_radius);
                if (dn_c != nullptr)
                {
                    dino_c = DinoNameOnly(dn_c);
                    bp_c = DinoBlueprint(dn_c);
                    species_c = DinoSpeciesDisplay(dn_c, bp_c);
                    sid1_c = dn_c->DinoID1Field();
                    sid2_c = dn_c->DinoID2Field();
                }
            }
        }
        // 算价 + 预检 + 入队待扣费单 —— 原 EnqueueBuyReq 的 plugin 分支（= PluginBuyCore）
        std::wstring safeErr;
        const std::wstring err = PluginBuyCore(j.player, j.trait, j.tier, dino_c, bp_c, sid1_c, sid2_c, nullptr, &safeErr, pc_c);
        if (!err.empty())
        {
            // 面板单（带 `id:`）的失败原因照旧直接 Say 给玩家（与原回调一致；聊天入口不重复发）
            if (!idTok.empty() && pc_c != nullptr)
                {
                    const std::wstring raw = (err.find(L'<') != std::wstring::npos) ? err : Msg(L"buy_fail", err);
                    const std::wstring& safe = safeErr.empty() ? err : safeErr;
                    SayRich(pc_c, (err.find(L'<') != std::wstring::npos) ? safe : Msg(L"buy_fail", safe), &raw);
                }
            MailboxAdd(L"ERR: " + err, true);
            return;
        }
        MailboxAdd(L"OK: queued id=" + std::to_wstring(sid1_c) + L":" + std::to_wstring(sid2_c) +
                   L" dino=" + dino_c + L" species=" + species_c, false);
    }

    // 线程修复（问题四）：插件自扣（charge_mode=plugin）的买单一律在这里扣点 ——
    //   原来在 EnqueueBuyReq（回调线程，原 3370/3404 行）同步连数据库，数据库慢时把聊天/
    //   控制台回调拖住。现在回调只入队（Job.need_charge=true），Tick（游戏线程）先扣点、
    //   占位、写流水、记审计，然后照旧发货。返回 false = 扣费失败，本单作废（不发货）。
    //  traitfix-chargesym（P0-1）：订单号生成收口成一处 —— 扣费成功路径与"提交不明"路径必须
    //   用同一个号段（PLUGIN-<tick取模>-<序号>，序号由 g_order_seq 续、启动扫描写回最大值），
    //   否则恢复扫描的 OrdersSeqOfOid / maxSeq 续号口径会分叉。
    std::wstring NewOrderId()
    {
        return L"PLUGIN-" + std::to_wstring(GetTickCount64() % 100000000ULL) +
               L"-" + std::to_wstring(++g_order_seq);
    }

    //  traitfix-chargesym（P0-1）：db 扣点"UPDATE 已发出但应答没拿到"（提交结果不明）的处置 ——
    //   与退款侧 UnknownCommit 对称（对照 :4027 起的"结局②：提交结果不明"分支）。
    //   为什么不能按原来的"扣费失败"放过：点数【可能已经扣走】，而放过 ⇒ 不发货、不落订单号、
    //   不落挂起记录、恢复扫描找不到 ⇒ 静默丢点（比"扣成功后落盘前崩"的已知毫秒窗更重：连锚点都没有）。
    //   四件事，全部沿用既有机制，不新造轮子：
    //     ① 生成订单号（与扣费成功路径同一份 NewOrderId）；
    //     ② 落 CHARGE_UNCLEAR 状态行 ⇒ OrdersScanPending 把它归 uncertain 桶：启动扫得到、
    //        进 ZeroARKTrait-needs-manual-review.txt，且【绝不自动重做】（自动补发=可能白发货，
    //        自动退费=可能白加点）；
    //     ③ 占位【保持】——不调 DecrementPendingCharge（结果不明期间不许玩家重复下单）；
    //     ④ 玩家回执说"待确认"（新键 charge_unclear）而不是"扣费失败"。
    //   返回 false ⇒ 本单不发货（词条一个都没加），等人工结清（口径同 A1 的 HoldBlockedOrderForOwnership）。
    bool HoldUnconfirmedChargeOrder(Job& j, const std::wstring& cerr)
    {
        const std::wstring oid = j.order.empty() ? NewOrderId() : j.order;
        j.order = oid;
        {
            std::lock_guard<std::mutex> lk(g_push_mu);
            g_pending_charge_oid[PendingKey(j.eos, j.trait, j.id1, j.id2)] = oid;
        }
        if (!OrdersWriteState(j, L"CHARGE_UNCLEAR",
                              L"扣费已发出但未获应答（提交结果不明），未发货，不自动重做，需人工核对"))
        {
            //  traitfix-chargesym2（残留②）：这一路【不许静默】。原样三件事（OrdersNoteNoJournal +
            //   审计"需人工对账" + 本条 error）就是既有 DELIVERING/REFUNDING/PENDING 意图行落盘失败
            //   的同一套机制（对照 :3005 发货侧 DELIVERING、:3984 退款侧 REFUNDING、
            //     :3179/:6161 的 PENDING 落盘失败处置）：
            //     · 日志写不进去 ⇒ 任何"往同一文件补标记"的办法都同样写不进去，不能靠再写一行
            //       来让它被扫到；所以这里走的是【显式喊人工】那一路：
            //     · error 级日志（插件日志里一眼可见，前缀带 MANUAL）+ 审计锚（trait_audit.log 持久、
            //       可 grep、QueryAuditByOrder 能按订单号查到）+ g_orders_nojournal 内存标记
            //       （终态写成时补"此前无挂起记录"审计）。
            //     · 话说明白：这单【恢复扫描看不到】，只能人工结清。
            OrdersNoteNoJournal(oid);
            AuditLog(L"挂起订单状态行落盘失败 | 订单=" + oid +
                     L" | 想写 CHARGE_UNCLEAR（扣费提交结果不明）未成 | 需人工对账");
            Log::GetLog()->error("[ZeroARKTrait] CHARGE_UNCLEAR JOURNAL WRITE FAILED order={} eos={} amount={} -> this order is INVISIBLE to the recovery scan: MANUAL reconciliation REQUIRED (see trait_audit.log)",
                                 AsaApi::Tools::Utf8Encode(oid), AsaApi::Tools::Utf8Encode(j.eos), j.cost);
        }
        if(!j.targetGuardOwner.empty())CloseJobTargetGuard(j,false); // uncertain debit remains guarded
        const std::wstring why = Msg(L"charge_unclear", oid);
        SetPendingError(j.eos, why);
        { const std::wstring safe = Msg(L"charge_unclear", ChatSafeValue(oid)); NotifyJobBuyer(j, why, &safe); }
        AuditLog(L"扣费提交结果不明 | 订单=" + oid + L" | 玩家=" + j.player + L" | 词条=" + j.trait +
                 L"[" + std::to_wstring(j.tier) + L"] | 实付=" + std::to_wstring(j.cost) +
                 L" | 原始错误=" + cerr +
                 L" | 状态=CHARGE_UNCLEAR（不自动重做）| 需人工核对（可能已扣，勿重复扣/重复退）");
        Log::GetLog()->error("[ZeroARKTrait] CHARGE UNKNOWN (db, sent but no reply) order={} eos={} amount={} reason={} -> kept CHARGE_UNCLEAR (manual)",
                             AsaApi::Tools::Utf8Encode(oid), AsaApi::Tools::Utf8Encode(j.eos), j.cost,
                             AsaApi::Tools::Utf8Encode(cerr));
        return false;
    }

    bool PluginChargeInTick(Job& j)
    {
        if (!j.need_charge) return true;
        if(!JobTargetGuardHeld(j)){AuditLog(L"购买目标租约不可验证，未扣款，需核对");return false;}
        auto* buyerObj=j.buyerController.Get();
        if(!buyerObj || !static_cast<AShooterPlayerController*>(buyerObj)->IsA(AShooterPlayerController::StaticClass())){CloseJobTargetGuard(j,true);DecrementPendingCharge(j);return false;}
        auto* buyer=static_cast<AShooterPlayerController*>(buyerObj);
        if(!buyer->NetConnectionField().Get() || std::wstring(*buyer->GetEOSId())!=j.eos || !UiPlayerIdentity::Matches(j.buyerPlayerDataId,UiCurrentPlayerDataId(buyer))) {
            CloseJobTargetGuard(j,true);DecrementPendingCharge(j);return false;
        }
        j.need_charge = false;
        if (j.cost <= 0 || j.eos.empty()) return true;   // 不用扣钱的单直接过

        //  traitfix8b（7）→ traitfix8c（2）：预占改【原子预占】——
        //   预检（PluginBuyCore）已在准入时同一把 g_push_mu 里 "查 + emplace" 占住了位
        //   （jj.pre_reserved=true 带过来）⇒ 8b 的"查与占之间空窗"在准入侧就已消除；
        //   这里再挡一道：同 key 还有"别的"在飞单就拒（正常时序不可能发生 —— 预检已原子拦住，
        //   纯防御）。没预占过的单（理论路径）就地原子补占，语义与任务书一致。
        //   扣费失败立刻释放这次预占（不泄漏 ⇒ 玩家下一次正常购买不被卡死）；
        //   扣费成功保持占位，发货/退款走到终态仍由既有 DecrementPendingCharge（:135-143）递减。
        bool pendingHit = false;
        {
            const std::wstring pk = PendingKey(j.eos, j.trait, j.id1, j.id2);
            std::lock_guard<std::mutex> lk(g_push_mu);
            std::map<std::wstring, int>::iterator itP = g_pending_charge.find(pk);
            const int cnt = (itP != g_pending_charge.end()) ? itP->second : 0;
            if (j.pre_reserved)
                pendingHit = (cnt > 1);        // 自己已占 1，>1 = 还有别的同 key 在飞单
            else if (cnt > 0)
                pendingHit = true;             // 没预占过但位被占 ⇒ 命中即拒
            else
            {
                ++g_pending_charge[pk];        // 就地原子预占（查 + emplace 同一把锁）
                j.pre_reserved = true;
            }
        }
        if (pendingHit)
        {
            if(!j.targetGuardOwner.empty())CloseJobTargetGuard(j,true); // no debit attempted
            const std::wstring whyP = Msg(L"pre_pending");
            SetPendingError(j.eos, whyP);                    // 下次推商店数据时搭 ||ERR| 回面板
            NotifyJobBuyer(j, Msg(L"buy_fail", whyP));   // 聊天栏异步回执（文案口径同扣费失败路径）
            AuditLog(L"扣费入口拒绝（占位重查命中） | 玩家=" + j.player + L" | 词条=" + j.trait +
                     L"[" + std::to_wstring(j.tier) + L"] | 原因=" + whyP);
            Log::GetLog()->warn("[ZeroARKTrait] plugin-charge REJECT (pending recheck hit): player={} trait={} tier={}",
                                AsaApi::Tools::Utf8Encode(j.player), AsaApi::Tools::Utf8Encode(j.trait), j.tier);
            return false;
        }

        std::wstring cerr;
        RefundDbOutcome chOut = RefundDbOutcome::NotCommitted;
        if (!ChargePoints(j.eos, j.cost, &cerr, &chOut))
        {
            //  traitfix-chargesym（P0-1）：先分流"提交结果不明" —— 它【不是】失败，不许走下面的
            //   放预占 + 失败回执（那样就是静默丢点）。判定与退款侧共用 DbErrMeansNotCommitted。
            if (chOut == RefundDbOutcome::UnknownCommit) return HoldUnconfirmedChargeOrder(j, cerr);
            //  traitfix8c（2）：扣费失败 ⇒ 立刻放掉这次预占 —— 放不掉 = 玩家这个"词条+龙"
            //   被占位卡死买不了第二单。DecrementPendingCharge 用同一键域（j.eos/trait/id1/id2）。
            if(!j.targetGuardOwner.empty())CloseJobTargetGuard(j,true); // definitive not committed
            DecrementPendingCharge(j);
            // ChargePoints 给的原因是硬编码中文 （msg_lang=en 时会"中英混着"）
            //   ⇒ 这里统一换成本地化文案 （认不出来就退回通用"扣费失败"）—— 与旧版同一段逻辑
            std::wstring whyC = Msg(L"charge_fail");
            if (ContainsI(cerr, L"点数不足"))          whyC = Msg(L"charge_no_points");
            else if (ContainsI(cerr, L"读不到"))       whyC = Msg(L"charge_no_eos");
            else if (ContainsI(cerr, L"数据库连不上")) whyC = Msg(L"charge_db_down");
            else if (ContainsI(cerr, L"查点数失败"))   whyC = Msg(L"charge_db_query");
            //  traitfix8d（2）：读点数文件失败给【专用文案】—— 原来落进通用 charge_fail，
            //   玩家看不出是"读点数文件失败"（原始 cerr 只在日志里）。键在两份 -messages-*.ini。
            else if (ContainsI(cerr, L"读点数文件失败")) whyC = Msg(L"charge_read_fail");
            const std::wstring whyFull = Msg(L"buy_no_points", std::to_wstring(j.cost), whyC);
            SetPendingError(j.eos, whyFull);   // 下次推商店数据时搭 ||ERR| 回面板
            NotifyJobBuyer(j, whyFull);    // 聊天栏异步回执（旧版是同步返回值）
            Log::GetLog()->warn("[ZeroARKTrait] plugin-charge FAILED (tick): player={} trait={} tier={} cost={} why={}",
                                AsaApi::Tools::Utf8Encode(j.player), AsaApi::Tools::Utf8Encode(j.trait),
                                j.tier, j.cost, AsaApi::Tools::Utf8Encode(cerr));
            return false;
        }
        //  v1.23.2（C）占位 → traitfix8c（2）：占位已在预检准入/本函数入口【原子】落位，
        //   这里不再重复 ++（重复 ++ 会让终态的一次递减放不干净 = 占位泄漏）。
        //   发货/退款终态的递减出口不动（ApplyJobToDino 尾部 / 各退款出口）。

        //  traitfix4（R-03）①：订单号改为 前缀+tick取模+自增序号 —— 挂起记录按订单号结账，
        //   光用 tick 取模在极端情况会撞号（撞号=把别人的单结掉）⇒ 加自增后缀保证唯一。
        //   traitfix5（修复2）：序号跨重启续用 —— 启动扫描取日志最大序号写回 g_order_seq
        //   （RecoverPendingOrders），重启后不会与历史日志里的号相撞。
        //   生成格式变化只影响审计/回执文案（查单按子串匹配），不碰任何对外协议。
        const std::wstring oid = j.order.empty() ? NewOrderId() : j.order;   // traitfix-chargesym（P0-1）：收口到 NewOrderId（与"提交不明"路径同一号段）
        j.order = oid;
        //  traitfix8e（P2-B）：登记 占位键→订单号（与预占/释放同一键域），供 `Trait 占位`
        //   列表关联显示；终态 DecrementPendingCharge 放干净时一并清掉。不参与任何判定。
        {
            std::lock_guard<std::mutex> lk(g_push_mu);
            g_pending_charge_oid[PendingKey(j.eos, j.trait, j.id1, j.id2)] = oid;
        }
        //  traitfix4（R-03）①：扣点成功后【先落挂起记录、再发货】——
        //   崩溃/停服时可从这份记录恢复（补发或退费，见 RecoverPendingOrders）。
        //   traitfix5（修复5）：落记录失败仍【不阻断发货】——取向不变：阻断=扣了钱永远不发货，
        //   代价更大。但失败必须能被后续发现，双保险：
        //     ① 审计"订单无日志覆盖"（trait_audit.log 持久，可 grep，QueryAuditByOrder 能查到）；
        //     ② 内存标记 g_orders_nojournal —— 终态写成时补一条"此前无挂起记录"审计，
        //        人工对账能看到这个订单从头到尾没被恢复机制覆盖过。
        //   残余风险：扣点 SQL 提交成功 与 挂起记录落盘 之间仍有毫秒级窗口，属已知妥协（见报告）。
        if (!OrdersMarkPending(j))
        {
            OrdersNoteNoJournal(oid);
            AuditLog(L"挂起订单仍在挂起 | 订单=" + oid + L" | 订单无日志覆盖（orders.log 写不进）| 发货照常 | 需人工对账");
        }
        // v1.24.0：写一行流水（负数 = 扣点）⇒ 事后能按笔对账；失败只记日志、不影响发货 ✓
        LedgerAppend(j.eos, L"TRAIT-BUY " + oid + L" " + j.trait + L"[" + std::to_wstring(j.tier) + L"]", -j.cost);
        AuditLog(L"插件扣费 | 订单=" + oid + L" | 玩家=" + j.player + L" | 词条=" + j.trait +
                 L"[" + std::to_wstring(j.tier) + L"] | 实付=" + std::to_wstring(j.cost) +
                 L" | 点数模式=" + g_shop_points_mode);
        Log::GetLog()->info("[ZeroARKTrait] plugin-charge OK (tick): player={} trait={} tier={} cost={} mode={}",
                            AsaApi::Tools::Utf8Encode(j.player), AsaApi::Tools::Utf8Encode(j.trait), j.tier, j.cost,
                            AsaApi::Tools::Utf8Encode(g_shop_points_mode));
        return true;
    }

    //  traitfix4（R-03）③：启动时扫一遍未结的挂起订单 —— 【必须二选一处理掉，不许静默留着】
    //   · 能补发（订单带 DinoID / 目标玩家在线）：把原单重新入队（kind=1、need_charge=false，
    //     不再扣钱），复用既有的发货/搜索/退款路径 —— 发货成功结 DELIVERED、失败自动退费结 REFUNDED；
    //   · 不能补发（龙不在了/玩家不在线）：走既有退款路径退费；
    //   · charge_mode 已不是 plugin：插件无权再动点数 ⇒ 写审计"仍在挂起"交人工，不算静默（有账可查）；
    //   · 退款也失败（数据库不通）：记录保持 PENDING，下次启动再试（审计里留痕）。
    //   traitfix5（修复1/2/3）新增分支：
    //   · 日志里最后一行是 DELIVERING/REFUNDING：副作用做没做【不可知】⇒ 绝不盲目重做
    //     （防重复加词条/重复加点），写审计"状态不确定，需人工核对"并保持挂起（宁可不做）；
    //   · 出现过未知/损坏状态行的订单（traitfix6 修复4）：一律排除出自动恢复、进人工桶
    //     （口径：未知行 = 保守按挂起处理 —— 那条未知行可能是拼错的新意图，不盲重做）；
    //   · 文件存在但打不开：warn+审计后放弃恢复（与"没有挂起单"严格分开，修复3）；
    //   · 启动扫描顺手把日志里见过的最大订单序号写回 g_order_seq（修复2：跨重启续号）。
    //   时机：Plugin_Init 里调用（早于 Tick 启动），Tick 里等服务器 Ready 后才真正消化这些恢复单。
    // ================= traitfix8（1）：人工核对订单清单落文件 =================
    //   问题：全损坏订单的汇总审计与逐行审计都有 20 条上限 ⇒ 超过 20 条时计数是准的、
    //     但第 21 条之后的订单号在清单里定位不到（数据本身安全：压实保留、不自动恢复）。
    //   方案（择一里的"落文件"）：每次启动恢复扫描后【整体重写】
    //     ZeroARKTrait-needs-manual-review.txt（与订单日志同目录），一行一条
    //     `订单号 | 最后已知状态 | 原因`，头部带生成时间与总数。覆盖三类人工桶：
    //     uncertain（意图行未终态）/ manual（出现过未知/损坏状态行）/ corruptOnly（订单号全损坏）。
    //   失败不许静默：打不开、写坏、flush 后流不 good、写完文件竟不存在 ⇒ warn + 审计。
    //   选择理由（报告同步说明）：文件方案让每一条都能直接定位，不需要新增配置键，
    //     也没有"还有 N 条见 X"的二次跳转；审计里 20 条上限保留（防审计文件刷屏），
    //     但尾部指向本文件，人工永远有全量明细可查。
    //   时机：RecoverPendingOrders 里、扫描成功（readable=true）后调用；订单日志不存在
    //     （从没有挂起过）或打不开时【不写】—— 打不开时清单会是假的"0 条"，误导人工
    //     （此时已有"订单日志打不开"的 warn+审计喊人，口径见 OrdersScanPending）。
    bool WriteManualReviewFile(const OrdersScanResult& scan)
    {
        const std::string path = AsaApi::Tools::GetCurrentDir() +
                                 "/ArkApi/Plugins/ZeroARKTrait/ZeroARKTrait-needs-manual-review.txt";
        const size_t total = scan.uncertain.size() + scan.manual.size() + scan.corruptOnly.size();
        std::string out;
        out += "# ZeroARKTrait 需人工核对订单清单（每次启动恢复扫描后整体重写）\r\n";
        out += "# 生成时间: " + AsaApi::Tools::Utf8Encode(NowStamp()) + "\r\n";
        out += "# 共 " + std::to_string((unsigned long long)total) + " 条 = 意图行未终态 " +
               std::to_string((unsigned long long)scan.uncertain.size()) + " + 未知/损坏状态行 " +
               std::to_string((unsigned long long)scan.manual.size()) + " + 订单号全损坏 " +
               std::to_string((unsigned long long)scan.corruptOnly.size()) + "\r\n";
        out += "# 行格式: 订单号 | 最后已知状态 | 原因\r\n";
        for (size_t i = 0; i < scan.uncertain.size(); ++i)
        {
            const PendingOrderRec& p = scan.uncertain[i];
            out += AsaApi::Tools::Utf8Encode(p.oid + L" | " +
                     (p.lastState.empty() ? std::wstring(L"(无已知状态行)") : p.lastState) +
                     L" | 意图行(DELIVERING/REFUNDING/CHARGE_UNCLEAR)已落盘但终态未落盘，副作用做没做不可知，为防重复发货/重复退款不自动重做") + "\r\n";
        }
        for (size_t i = 0; i < scan.manual.size(); ++i)
        {
            const PendingOrderRec& p = scan.manual[i];
            out += AsaApi::Tools::Utf8Encode(p.oid + L" | " +
                     (p.lastState.empty() ? std::wstring(L"(无已知状态行)") : p.lastState) +
                     L" | 出现过未知/损坏状态行，已排除出自动恢复，保守按挂起处理") + "\r\n";
        }
        for (std::set<std::wstring>::iterator it = scan.corruptOnly.begin();
             it != scan.corruptOnly.end(); ++it)
        {
            out += AsaApi::Tools::Utf8Encode(*it + L" | (无已知状态行)" +
                     L" | 订单号形态损坏（应为 PLUGIN-<tick取模>-<序号>），整单保留、不自动恢复") + "\r\n";
        }
        std::ofstream f(path.c_str(), std::ios::binary | std::ios::trunc);
        if (!f.is_open())
        {
            Log::GetLog()->warn("[ZeroARKTrait] manual-review list WRITE FAILED (open): {}", path);
            AuditLog(L"人工核对订单清单写入失败 | 打不开 " +
                     AsaApi::Tools::Utf8Decode(path) + L" | " + std::to_wstring((unsigned long long)total) +
                     L" 条需人工核对的订单没有全量明细文件，需人工从订单日志逐条核对");
            return false;
        }
        f.write(out.c_str(), (std::streamsize)out.size());
        f.flush();
        const bool bad = !f.good();
        f.close();
        if (bad || GetFileAttributesA(path.c_str()) == INVALID_FILE_ATTRIBUTES)
        {
            Log::GetLog()->warn("[ZeroARKTrait] manual-review list WRITE FAILED (write/flush, disk full?): {}", path);
            AuditLog(L"人工核对订单清单写入失败（写坏/磁盘满？）| " +
                     AsaApi::Tools::Utf8Decode(path) + L" | 需人工从订单日志逐条核对");
            return false;
        }
        if (total > 0)
            Log::GetLog()->warn("[ZeroARKTrait] R-03 recovery: {} order(s) need manual review - full list written to ZeroARKTrait-needs-manual-review.txt",
                                total);
        return true;
    }

    //  traitfix-hardening2（②b）：恢复单 cost 的合法上界 —— 取【现价表最大基础价】×【最大层级系数】×
    //    【最大物种系数】再留 4 倍余量（覆盖四舍五入与日后调价）。三个来源都与本文件算价路径同源：
    //      g_shop_price_table（价表，载入时已限有限正数且 ≤1e9，见 LoadShopPriceTable）/
    //      g_shop_tier_coef（1 / 1.5 / 2）/ g_shop_species_table（物种系数）。
    //    返回 0 = 算不出上界（价表为空，异常状态）⇒ 调用方跳过上界校验（只要求 cost 为正），并记 warn。
    //    为什么这么取：恢复单的 cost 是当初的真实扣费额，绝不可能超过"最贵词条 × 最高层级 × 最高物种系数"；
    //      损坏的 WAL 行（如 cost=999999999）会远超此界 ⇒ 拦下。
    long long RecoverCostUpperBound()
    {
        double maxPrice = 0.0;
        for (size_t i = 0; i < g_shop_price_table.size(); ++i)
            if ((double)g_shop_price_table[i].second > maxPrice) maxPrice = (double)g_shop_price_table[i].second;
        if (maxPrice <= 0.0) return 0;   // 价表为空 ⇒ 算不出上界
        double maxTier = 0.0;
        for (int i = 0; i < 3; ++i)
            if ((double)g_shop_tier_coef[i] > maxTier) maxTier = (double)g_shop_tier_coef[i];
        double maxSpec = 0.0;
        for (size_t i = 0; i < g_shop_species_table.size(); ++i)
            if (g_shop_species_table[i].second > maxSpec) maxSpec = g_shop_species_table[i].second;
        const double bound = maxPrice * (maxTier > 0.0 ? maxTier : 1.0) *
                             (maxSpec > 0.0 ? maxSpec : 1.0) * 4.0;
        if (bound >= (double)INT_MAX) return (long long)INT_MAX;
        return (long long)(bound + 0.5);
    }

    void RecoverPendingOrders()
    {
        const OrdersScanResult scan = OrdersScanPending();
        // traitfix5（修复2）：序号续用 —— 日志里见过的最大序号必须顶住，否则重启后 seq 归零，
        //   新单可能与历史订单号相撞（扫描器以订单号为 key ⇒ 两单并成一单）
        if (scan.maxSeq > g_order_seq.load())
            g_order_seq.store(scan.maxSeq);
        // traitfix5（修复3）：文件存在但打不开 ⇒ 未结单无法自动恢复，必须在扫描里已经喊过
        //   （warn + 审计），这里明确放弃 —— 不能与"没有挂起单"同待遇静默返回
        if (scan.exists && !scan.readable)
        {
            AuditLog(L"订单日志打不开，本轮启动恢复放弃 | 需人工核对 ZeroARKTrait-orders.log 与 trait_audit.log");
            return;
        }
        // traitfix5（修复4）：先拿全恢复要用的信息（scan），再按配置压实日志 ——
        //   压实失败不影响恢复（信息已在内存），压实保留未结/未知/续号锚点的全部历史行
        OrdersCompactJournal(scan);
        // traitfix8（1）：人工核对清单整体重写落文件 —— 三类人工桶（意图未终态/未知损坏状态行/
        //   订单号全损坏）每一条都进文件，不再受审计 20 条上限约束（函数内注释有选型与失败口径）。
        //   只在日志真正读成功时写：不存在（从没有挂起过）或打不开时写出来会是假"0 条"清单
        if (scan.readable)
            WriteManualReviewFile(scan);
        // traitfix5（修复1）：不确定状态的订单 —— 逐单审计"状态不确定，需人工核对"，保持挂起
        for (size_t i = 0; i < scan.uncertain.size(); ++i)
        {
            const PendingOrderRec& p = scan.uncertain[i];
            AuditLog(L"挂起订单状态不确定，需人工核对 | 订单=" + p.oid + L" | 玩家=" + p.player +
                     L" | 词条=" + p.trait + L"[" + p.tier + L"] | 实付=" + p.cost +
                     L" | 原因=意图行(DELIVERING/REFUNDING/CHARGE_UNCLEAR)已落盘但终态未落盘，副作用做没做不可知，为防重复发货/重复退款不自动重做");
        }
        if (!scan.uncertain.empty())
            Log::GetLog()->warn("[ZeroARKTrait] R-03 recovery: {} order(s) in uncertain state (DELIVERING/REFUNDING/CHARGE_UNCLEAR) - manual check required, see audit",
                                scan.uncertain.size());
        // traitfix5（修复3）/ traitfix6（修复4）：出现过未知/损坏状态行的订单 —— 不自动恢复，交人工
        if (!scan.manual.empty())
            Log::GetLog()->warn("[ZeroARKTrait] R-03 recovery: {} order(s) with unknown/corrupt state lines - manual check required, see audit",
                                scan.manual.size());
        // traitfix7（修复4）：订单号全损坏的订单也要汇总进人工清单 —— 原来只有逐行"订单号形态
        //   损坏"的审计（20 条上限）可见，缺一条汇总喊人。数据安全口径不变：不自动重做、压实整单保留。
        if (!scan.corruptOnly.empty())
        {
            std::wstring oids;
            size_t shown = 0;
            for (std::set<std::wstring>::iterator it = scan.corruptOnly.begin();
                 it != scan.corruptOnly.end() && shown < 20; ++it, ++shown)
                oids += (oids.empty() ? L"" : L", ") + *it;
            if (scan.corruptOnly.size() > shown)
                oids += L", …（其余 " + std::to_wstring(scan.corruptOnly.size() - shown) +
                        L" 条全量明细见 ZeroARKTrait-needs-manual-review.txt）";
            Log::GetLog()->warn("[ZeroARKTrait] R-03 recovery: {} order(s) with ALL order-number lines corrupted - manual check required",
                                scan.corruptOnly.size());
            AuditLog(L"共 " + std::to_wstring(scan.corruptOnly.size()) +
                     L" 条订单号形态损坏的订单需人工核对（不自动恢复，压实整单保留）| 订单号=" + oids);
        }
        if (scan.pending.empty()) return;
        Log::GetLog()->warn("[ZeroARKTrait] R-03 recovery: {} PENDING order(s) found in orders journal", scan.pending.size());
        for (size_t i = 0; i < scan.pending.size(); ++i)
        {
            const PendingOrderRec& p = scan.pending[i];
            AuditLog(L"挂起订单启动扫描 | 订单=" + p.oid + L" | 玩家=" + p.player + L" | 词条=" + p.trait +
                     L"[" + p.tier + L"] | 实付=" + p.cost + L" | 处理=能补发就补发，不能补发就退费");
            if (g_charge_mode != L"plugin")
            {
                AuditLog(L"挂起订单仍在挂起 | 订单=" + p.oid + L" | 原因=当前 charge_mode=" + g_charge_mode +
                         L"（非 plugin，插件无权动点数）| 需人工对账");
                continue;
            }
            Job r;
            r.kind = 1;
            r.player = p.player;
            r.trait = p.trait;
            r.eos = p.eos;
            r.order = p.oid;
            //  traitfix-hardening2（②b）：恢复 WAL 的 tier/cost 严校验 ——
            //    tier 必须 0..2；cost 必须是 1..上界（上界见 RecoverCostUpperBound 的注释）的正整数。
            //    原来这两段直接 _wtoi（"abc"→0、"5"→5、超大值照收）⇒ 形状完整但值损坏的 PENDING 行
            //    会让越界层级进引擎 / cost<=0 绕过退款。不合规 ⇒ 不自动投递，记 error + 审计，
            //    进人工核对（订单留在日志，压实整单保留）。StrictInt 要求整串合法（不许前缀解析）。
            {
                int tierV = 0, costV = 0;
                if (!StrictInt(p.tier, tierV) || tierV < 0 || tierV > 2)
                {
                    Log::GetLog()->error("[ZeroARKTrait] recovery order REJECTED (bad tier): order={} tier=[{}]",
                                         AsaApi::Tools::Utf8Encode(p.oid), AsaApi::Tools::Utf8Encode(p.tier));
                    AuditLog(L"挂起订单仍在挂起 | 订单=" + p.oid + L" | 玩家=" + p.player +
                             L" | 词条=" + p.trait + L"[" + p.tier + L"]" +
                             L" | 原因=tier 字段非法（tier=[" + p.tier + L"]，须为 0/1/2），不自动投递 | 需人工对账");
                    continue;
                }
                const long long costBound = RecoverCostUpperBound();
                const bool costOk = StrictInt(p.cost, costV) && costV > 0 &&
                                    (costBound <= 0 || (long long)costV <= costBound);
                if (!costOk)
                {
                    Log::GetLog()->error("[ZeroARKTrait] recovery order REJECTED (bad cost): order={} cost=[{}] bound={}",
                                         AsaApi::Tools::Utf8Encode(p.oid), AsaApi::Tools::Utf8Encode(p.cost), costBound);
                    AuditLog(L"挂起订单仍在挂起 | 订单=" + p.oid + L" | 玩家=" + p.player +
                             L" | 词条=" + p.trait + L"[" + p.tier + L"]" +
                             L" | 原因=cost 字段非法（cost=[" + p.cost + L"]，须为 1.." +
                             (costBound > 0 ? std::to_wstring(costBound) : std::wstring(L"(价表为空，未设上界)")) +
                             L" 的整数），不自动投递 | 需人工对账");
                    continue;
                }
                if (costBound <= 0)
                    Log::GetLog()->warn("[ZeroARKTrait] recovery cost upper bound not computable (price table empty); "
                                        "only positive-integer check applied for order={}", AsaApi::Tools::Utf8Encode(p.oid));
                r.tier = tierV;
                r.cost = costV;
            }
            //  traitfix8d（4b）：恢复单 DinoID 段整串十进制 + UINT 范围校验 —— 原来直接
            //   _wtoi64 截低 32 位再 cast，日志损坏值（超范围/夹字母）会回绕成另一只龙，
            //   自动补发可能发到错误目标。非法 ⇒ 不自动投递，审计喊人（订单留在日志里，
            //   压实整单保留，人工核对后再处理）。
            {
                unsigned int a = 0, b = 0;
                if (!ParseDinoIdU32(p.id1, a) || !ParseDinoIdU32(p.id2, b))
                {
                    AuditLog(L"挂起订单仍在挂起 | 订单=" + p.oid + L" | 玩家=" + p.player +
                             L" | 词条=" + p.trait + L"[" + p.tier + L"]" +
                             L" | 原因=DinoID 字段非法（id1=" + p.id1 + L" id2=" + p.id2 +
                             L"，须为 0..4294967295 的整数），不自动投递 | 需人工对账");
                    continue;
                }
                r.id1 = a;
                r.id2 = b;
            }
            r.by_id = (r.id1 != 0);      // 带了 DinoID 的单恢复时仍按 id 精确发货（找不到就退款）
            r.recover = true;            // 审计标"补发"
            //  traitfix8d（3b）：恢复挂起单【登记进占位表】—— 原来恢复单不进 g_pending_charge，
            //   恢复期同 key 的新买单能照常预占、扣费（旧单还没结清 ⇒ 同一"词条+龙"双扣/双发）；
            //   且恢复单发货尾部的递减会按 key 递减掉【别人】的占位。现在口径与正常下单一致：
            //   id1!=0 且有 EOS 才登记（与买单预检的放占位前提相同）；恢复单走到终态
            //   （补发成功 / 退款确认成功）时由既有 DecrementPendingCharge 按同一键域释放。
            //   入队失败 / 归属复核拦截（不补发不退费）时占位保持 —— 订单未结，不该放。
            if (r.id1 != 0 && !r.eos.empty())
            {
                std::lock_guard<std::mutex> lk(g_push_mu);
                const std::wstring pkRec = PendingKey(r.eos, r.trait, r.id1, r.id2);
                ++g_pending_charge[pkRec];
                g_pending_charge_oid[pkRec] = p.oid;   // traitfix8e（P2-B）：恢复单登记带订单号
            }
            std::wstring qerr;
            if (!EnqueueJob(r, &qerr))
                AuditLog(L"挂起订单仍在挂起 | 订单=" + p.oid + L" | 原因=恢复队列已满（" + qerr +
                         L"），下次启动再处理");
            else
                Log::GetLog()->info("[ZeroARKTrait] R-03 recovery order requeued: order={} player={} trait={} tier={} cost={} dino={}:{}",
                                    AsaApi::Tools::Utf8Encode(p.oid), AsaApi::Tools::Utf8Encode(p.player),
                                    AsaApi::Tools::Utf8Encode(p.trait), r.tier, r.cost, r.id1, r.id2);
        }
    }

    void PumpUiAsync();

    void Tick()
    {
        // HB：心跳（每 10 次 Tick 打一行 = 约 10 秒一行）
        //   排查"玩家在线但插件零日志"：先确认 Tick 到底有没有在被调用。
        {
            static int hb = 0;
            if (++hb % 10 == 1)
                Log::GetLog()->info("[ZeroARKTrait] HB tick alive #{} status={}", hb, (int)AsaApi::GetApiUtils().GetStatus());
        }
        if (AsaApi::GetApiUtils().GetStatus() != AsaApi::ServerStatus::Ready) return;

        PumpUiAsync(); // UI worker continuations only; never wait for the worker here.
        PumpQuoteUi(); // Bounded player-bound read-only quotes on the game thread.
        PumpNotifications();   // 把排队中的"结果+原因"推给已上线的玩家

        ScanModCca();   // M4a：每秒扫一次 mod 的 CCA（Tick 本身是 1 秒一次）

        // A cold open processes its own catalog at the next tick without resetting
        // the server-wide cadence or running all players' points and alias queries.
        {
            const auto now=GetTickCount64();
            const auto last=g_shop_push_last.load();
            const bool regular=!last || now-last>=static_cast<unsigned long long>(g_shop_push_seconds)*1000ULL;
            const bool pending=ColdStatusPending(now);
            if (regular) g_shop_push_last=now;
            if (regular || pending) PushShopDataToBuff(!regular);
        }


        // 有搜索在进行时，本 Tick 只推进搜索（保证每 Tick 工作量有硬上限）
        if (g_search.active)
        {
            AdvanceSearch();
            return;
        }

        Job j;
        {
            // 与人工结清使用同一锁序：先 g_push_mu 再 g_mu。出队与处理中登记原子可见，
            // 结清要么看到队列项，要么看到下面的处理中计数，不会观察到两边都为空。
            std::lock_guard<std::mutex> pendingLock(g_push_mu);
            std::lock_guard<std::mutex> queueLock(g_mu);
            if (g_jobs.empty()) return;
            j = g_jobs.front();
            g_jobs.erase(g_jobs.begin());
            if (IsPendingChargeJob(j))
                ++g_pending_charge_processing[PendingKey(j.eos, j.trait, j.id1, j.id2)];
        }
        PendingChargeProcessingGuard pendingProcessing(j);   // 所有 Tick 提前 return 均自动清除处理中标记
        //  traitfix8b（8）：装入这条任务的调用方标识 —— 执行体里的 MailboxAdd 按它给回执打标；
        //   j.caller 为空（老路径）⇒ 打空标 ⇒ 任何 drain 都能取，行为与旧版一致
        g_result_caller_now = j.caller;

        // 线程修复（问题二）：算价任务 —— 只能在这里（游戏线程）执行引擎调用与 ProcessEvent
        if (j.kind == 14) { RunQuoteJob(j); return; }

        // 线程修复（第二轮）：预检 / 推商店数据 / 查点数 / 改点数 —— 同样只能在这里（游戏线程）
        //   执行引擎调用与数据库操作，结果写进结果信箱（`Trait 结果` 取走）
        // 线程修复（第三轮）：查折扣(19) / 提示·数据(20) / 买·plugin 模式(21) —— 同上
        if (j.kind == 15) { RunPrecheckJob(j); return; }
        if (j.kind == 16) { RunPushShopJob(j); return; }
        if (j.kind == 17) { RunPointsQueryJob(j); return; }
        if (j.kind == 18) { RunPointsUpdateJob(j); return; }
        if (j.kind == 19) { RunDiscountJob(j); return; }
        if (j.kind == 20) { RunSayJob(j); return; }
        if (j.kind == 21) { RunBuyJob(j); return; }

        if(j.recover && j.targetGuardOwner.empty()){AuditLog(L"旧订单恢复暂停：目标租约需人工核对");return;}
        // 线程修复（问题四）：插件自扣的单 —— 在这里（游戏线程）扣点+写流水，失败就作废
        if (j.need_charge && !PluginChargeInTick(j)) return;

        if (j.by_id || j.by_name) StartSearch(j);
        else                      RunJobNow(j);
    }

    std::wstring HelpText()
    {
        // 回执尽量走 ASCII（RCON 通道只支持 ASCII；游戏内控制台看得到中文部分）
        return L"ZeroARKTrait: Trait <list|liebiao> <target> | <add|jia> <target> <trait> [level 1-3] | "
               L"<del|shan> <target> <trait> | <order|dingdan> <订单号> <target> <trait> [level] | "
               L"<pack|libao> <target> <词条1,词条2,…> | <query|chadan> <订单号> | "
               L"<ledger|liushui|流水> [EOS] [条数1-20] | <menu|caidan> | <names|词条名> | "
               L"<panel|面板> <玩家> [auto] | <say|提示> <玩家> <文本> | <data|数据> <玩家> <文本> "
               L"| <买> <玩家> <词条> [级别1/2/3] / <取单> / <单结> <id> [fail] / <单清> "
               L"| <占位|zhanwei/pending> 列出扣费占位；<占位 清|zhanwei qing|pending clear> <key> 人工结清（先人工核对订单结局） "
               L"| <龙|long/near> <玩家> [半径] [zs] "
               L"| <结果|jieguo/lastresult> 取走预检/推商店数据/查点数/改点数/查折扣/提示/数据/买（plugin 模式）的异步结果（最近 20 条） "
               L"| target = <player name> | id:<DinoID1>[:<DinoID2>] | name:<恐龙名子串> "
               L"| 中文: 列表/加/删/订单/礼包/查单/流水/菜单/帮助/面板/买/取单/单结/龙/结果；审计 → trait_audit.log；"
               L"点数流水 → 数据库表 arkshoplogtransactions（负数=扣点、正数=退点）；"
               L"玩家在聊天里输入 trait 会出**游戏内编号菜单**（trait 5 = 面板；trait 买 = 游戏内下单；"
               L"trait 龙 = 我附近的已驯服龙，trait 选 <序号> 选定）";
    }

    // kind: 1=add 2=del 3=list
    void Enqueue(int kind, const std::wstring& rest, std::wstring& reply)
    {
        std::vector<std::wstring> t;
        Split(Trim(rest), t);

        Job j;
        j.kind = kind;

        if ((kind == 1 || kind == 2) && t.size() >= 2)
        {
            if (!ParseTargetToken(t[0], j))
            {
                //  traitfix8d（4a）：id 段非法（非整串数字 / 超 0..4294967295）明确拒绝
                reply = L"ERR: id 参数必须是 0..4294967295 的整数（id:<DinoID1>[:<DinoID2>]），收到的是 [" +
                        t[0] + L"]，命令已拒绝";
                AuditLog(L"管理命令拒绝（id 非法） | kind=" + std::to_wstring(kind) + L" | 收到=" + t[0]);
                return;
            }
            //  traitfix8b（2）：方括号层级整串校验（[2oops] 不再被前缀解析收成 2 级）
            if (!ParseTraitToken(t[1], j.trait, j.tier))
            {
                reply = L"ERR: 方括号层级只能是数字（0/1/2，对应面板 1/2/3 级），收到的是 " + t[1] + L"，命令已拒绝";
                AuditLog(L"管理命令拒绝（层级非法） | kind=" + std::to_wstring(kind) +
                         L" | 目标=" + j.player + L" | 收到词条=" + t[1]);
                return;
            }
            if (t.size() >= 3 && j.tier == 0)
            {
                //  traitfix8b（2）：空格写法的层级也整串校验（2oops 不再被 _wtoi 当 2 级静默收下）
                if (!AllDigits(t[2]))
                {
                    reply = L"ERR: 层级只能是 0/1/2（对应面板 1/2/3 级），收到的是 " + t[2] + L"，命令已拒绝";
                    AuditLog(L"管理命令拒绝（层级非法） | kind=" + std::to_wstring(kind) +
                             L" | 目标=" + j.player + L" | 词条=" + j.trait + L" | 收到层级=" + t[2]);
                    return;
                }
                j.tier = _wtoi(t[2].c_str());   // 支持"词条 层级"空格写法
            }
            j.trait = NormalizeTraitName(j.trait);
            //  traitfix4（R-15）：管理侧层级必须落在内部 0~2 —— 原来不钳位直接进引擎
            //   （GeneTraits_AddInstanceOfGeneTraitIfPossible 的 tier 参数），越界值后果未知。
            //   越界【直接拒绝并回明确文案】（不静默改值）+ 写审计。
            if (j.tier < 0 || j.tier > 2)
            {
                reply = L"ERR: 层级只能是 0/1/2（对应面板 1/2/3 级），收到的是 " +
                        std::to_wstring(j.tier) + L"，命令已拒绝";
                AuditLog(L"管理命令拒绝（层级越界） | kind=" + std::to_wstring(kind) +
                         L" | 目标=" + j.player + L" | 词条=" + j.trait +
                         L" | 收到层级=" + std::to_wstring(j.tier));
                return;
            }
        }
        else if (kind == 3 && t.size() >= 1)
        {
            if (!ParseTargetToken(t[0], j))
            {
                //  traitfix8d（4a）：id 段非法明确拒绝
                reply = L"ERR: id 参数必须是 0..4294967295 的整数（id:<DinoID1>[:<DinoID2>]），收到的是 [" +
                        t[0] + L"]，命令已拒绝";
                return;
            }
        }
        else if (kind == 5 && t.size() >= 3)      // 订单：<订单号> <目标> <词条> [层级]
        {
            if (!g_order_enabled) { reply = L"ERR: 订单功能已被服主关闭（order_enabled=0）"; return; }
            j.order = t[0];
            if (!ParseTargetToken(t[1], j))
            {
                //  traitfix8d（4a）：id 段非法明确拒绝
                reply = L"ERR: id 参数必须是 0..4294967295 的整数（id:<DinoID1>[:<DinoID2>]），收到的是 [" +
                        t[1] + L"]，命令已拒绝";
                AuditLog(L"管理命令拒绝（id 非法） | kind=5(订单) | 订单号=" + j.order + L" | 收到=" + t[1]);
                return;
            }
            //  traitfix8b（2）：订单通道的方括号层级同样整串校验
            if (!ParseTraitToken(t[2], j.trait, j.tier))
            {
                reply = L"ERR: 方括号层级只能是数字（0/1/2，对应面板 1/2/3 级），收到的是 " + t[2] + L"，命令已拒绝";
                AuditLog(L"管理命令拒绝（层级非法） | kind=5(订单) | 订单号=" + j.order +
                         L" | 收到词条=" + t[2]);
                return;
            }
            j.trait = NormalizeTraitName(j.trait);
            j.kind = 1;                            // 订单 = 加词条（带审计）
            //  traitfix4（R-15）：订单通道同样不许带越界层级进引擎（与上面 加/删 同口径）
            if (j.tier < 0 || j.tier > 2)
            {
                reply = L"ERR: 层级只能是 0/1/2（对应面板 1/2/3 级），收到的是 " +
                        std::to_wstring(j.tier) + L"，命令已拒绝";
                AuditLog(L"管理命令拒绝（层级越界） | kind=5(订单) | 订单号=" + j.order +
                         L" | 词条=" + j.trait + L" | 收到层级=" + std::to_wstring(j.tier));
                return;
            }
        }
        else if (kind == 6 && t.size() >= 2)      // 礼包：<目标> <词条1,词条2,…>
        {
            if (!ParseTargetToken(t[0], j))
            {
                //  traitfix8d（4a）：id 段非法明确拒绝
                reply = L"ERR: id 参数必须是 0..4294967295 的整数（id:<DinoID1>[:<DinoID2>]），收到的是 [" +
                        t[0] + L"]，命令已拒绝";
                AuditLog(L"管理命令拒绝（id 非法） | kind=6(礼包) | 收到=" + t[0]);
                return;
            }
            for (size_t i = 1; i < t.size(); ++i)
            {
                std::vector<std::wstring> parts;
                SplitComma(t[i], parts);
                for (size_t k = 0; k < parts.size(); ++k)
                {
                    std::wstring nm; int tr = 0;
                    //  traitfix8b（2）：礼包里方括号层级同样整串校验
                    if (!ParseTraitToken(parts[k], nm, tr))
                    {
                        reply = L"ERR: 方括号层级只能是数字（0/1/2，对应面板 1/2/3 级），收到的是 " +
                                parts[k] + L"，命令已拒绝";
                        AuditLog(L"管理命令拒绝（层级非法） | kind=6(礼包) | 收到词条=" + parts[k]);
                        return;
                    }
                    nm = NormalizeTraitName(nm);
                    //  traitfix4（R-15）：礼包里任何一条越界层级 ⇒ 整条命令拒绝（不静默改值）
                    if (tr < 0 || tr > 2)
                    {
                        reply = L"ERR: 礼包层级只能是 0/1/2（对应面板 1/2/3 级），收到的是 " +
                                std::to_wstring(tr) + L"，命令已拒绝";
                        AuditLog(L"管理命令拒绝（层级越界） | kind=6(礼包) | 目标=" + j.player +
                                 L" | 词条=" + nm + L" | 收到层级=" + std::to_wstring(tr));
                        return;
                    }
                    if (!nm.empty()) j.bundle.push_back(std::make_pair(nm, tr));
                }
            }
            if (j.bundle.empty()) { reply = HelpText(); return; }
        }
        else if (kind == 7 && t.size() >= 1)      // 查单：<订单号>
        {
            j.order = t[0];
            j.kind = 7;
        }
        else if (kind == 11 && t.size() >= 1)     // v1.9.2 无敌：<玩家>
        {
            j.player = t[0];
        }
        else if (kind == 12 && t.size() >= 1)     // v1.9.7 面板：<玩家> [auto|自动]
        {
            j.player = t[0];
            // v1.9.9：第二个词写 auto/自动 ⇒ 用 bAutoClose=true 弹窗（免得玩家找不到关掉的办法）
            if (t.size() >= 2 && (t[1] == L"auto" || t[1] == L"Auto" || t[1] == L"自动")) j.tier = 1;
        }
        else if (kind == 13 && t.size() >= 1)     // v1.11.0 龙列表：<玩家> [半径] [zs]
        {
            j.player = t[0];
            for (size_t i = 1; i < t.size(); ++i)
            {
                if (t[i] == L"zs" || t[i] == L"ZS" || t[i] == L"mod" || t[i] == L"Mod" || t[i] == L"数据")
                    j.tier = 1;                                   // 只发 #ZS| 结构化行
                else
                {
                    const float r = (float)_wtof(t[i].c_str());
                    //  traitfix8i（3）：只加一个上界。半径最终会被 (int)radius 打进列表头
                    //   （DinoListText / #ZS|DINOLIST 结构化行），浮点转 int 超界 = 未定义行为；
                    //   上界取 1e8 cm = 1000 公里（默认 list_radius 才 8000cm=80 米），
                    //   既远大于任何真实用法，又稳在 INT32_MAX 之下 ⇒ 合法值一条都不会被拒。
                    //   越界（含 +inf；NaN 本来就上不了原条件）= 这个参数当没写 ⇒ 回落到配置默认
                    //   list_radius（与"没填半径"同一条路，不新增语义、不动默认阈值）。
                    if (r > 0.f && r <= 100000000.f) j.radius = r;
                }
            }
        }
        else
        {
            reply = HelpText();
            return;
        }

        std::wstring qerr;
        if (!EnqueueJob(j, &qerr))   // traitfix4（R-14）：统一入队口，队列满即拒
        {
            reply = qerr;
            AuditLog(L"管理任务拒绝（队列已满） | kind=" + std::to_wstring(kind) +
                     L" | 目标=" + j.player + L" | " + qerr);
            return;
        }
        reply = L"OK: accepted (result -> that player's screen + server log)";
        Log::GetLog()->info("[ZeroARKTrait] queued kind={} player={} trait={}", kind,
                            AsaApi::Tools::Utf8Encode(j.player), AsaApi::Tools::Utf8Encode(j.trait));
    }

    // ---------------------------------------------- v1.9.8 面板文本（机器人推送 → 玩家 trait 5 看）
    // 价目/文案的**唯一权威在机器人侧**（trait_shop.py 读价目表 JSON）；插件只当显示器：
    // 机器人分块推 `Trait 面板文本 <0首块|1续块> <文本>`，插件缓存；玩家 `trait 5` 时用缓存内容弹窗。
    void SetPanelTextChunk(const std::wstring& rest, std::wstring& reply)
    {
        const std::wstring t = Trim(rest);
        const size_t sp = t.find(L' ');
        if (sp == std::wstring::npos)
        {
            reply = L"用法: Trait 面板文本 <0首块|1续块> <文本>";
            return;
        }
        //  traitfix8d（5）：flag 只认协议值 "0"（首块重置）/ "1"（续块追加）—— 原来
        //   _wtoi(...)==0 把 "x0"/非数字 flag 全当成 0，错误清掉此前缓存的正文再追加。
        //   与 CacheShopPrice 的价目 flag 同一协议校验口径：非法整块拒绝，不碰缓存。
        const std::wstring flag = t.substr(0, sp);
        if (flag != L"0" && flag != L"1")
        {
            reply = L"ERR: 面板文本 flag 只能是 0（首块重置）或 1（续块追加），收到的是 [" + flag + L"]，本次未处理";
            Log::GetLog()->warn("[ZeroARKTrait] panel text chunk REJECTED: flag must be 0 or 1, got [{}]",
                                AsaApi::Tools::Utf8Encode(flag));
            return;
        }
        const bool reset = (flag == L"0");
        const std::wstring body = t.substr(sp + 1);
        std::wstring out;
        for (size_t i = 0; i < body.size(); ++i)                    // 允许用字面 \n 表示换行
        {
            if (body[i] == L'\\' && i + 1 < body.size() && body[i + 1] == L'n') { out += L'\n'; ++i; }
            else out += body[i];
        }
        size_t totalAfter = 0;
        {
            std::lock_guard<std::mutex> lk(g_panel_mu);   // 线程修复：g_panel_body 会与 Tick 并发读 ⇒ 加锁
            if (reset) g_panel_body.clear();
            g_panel_body += out;
            totalAfter = g_panel_body.size();
        }
        reply = L"OK: panel text " + std::wstring(reset ? L"reset+" : L"append+") +
                std::to_wstring(out.size()) + L" chars, total=" + std::to_wstring(totalAfter);
        Log::GetLog()->info("[ZeroARKTrait] 面板文本 {} {} 字（累计 {} 字）",
                            reset ? "重置" : "追加", out.size(), totalAfter);
    }

    // 返回空串 = 入队成功；否则是给玩家的失败原因
    // 数这只龙身上一共有几条词条 —— 引擎对"词条总数已满/物种不支持"这类拒绝
    //   不给原因（实测 2026-09-27：reason 是空串）⇒ 自己数出来，给玩家一句可行动的话
    //   注意：kTraitNames 里有别名行（顽强/坚韧=Tenacious、游泳=Swimmer、吸血=嗜血=Vampiric）
    //   ⇒ 必须按英文名去重，否则同一条词条会被数两次
    int CountTraitsOnDino(APrimalDinoCharacter* dn)
    {
        if (dn == nullptr) return 0;
        UGeneTraitDefinitions* defs = TraitDefs();
        if (defs == nullptr) return 0;
        std::map<std::wstring, int> seen;
        int total = 0;
        for (size_t i = 0; i < _countof(kTraitNames); ++i)
        {
            const std::wstring en = kTraitNames[i].en;
            if (seen.find(en) != seen.end()) continue;   // 别名行跳过
            seen[en] = 1;
            const std::string a = AsaApi::Tools::Utf8Encode(en);
            total += defs->GeneTraits_GetCountOfGeneTraitStacksThisCreatureHas(dn, FName(a.c_str()));
        }
        return total;
    }

    std::wstring EnqueueBuyReq(const std::wstring& player, const std::wstring& trait, int tier,
                               const std::wstring& dino, const std::wstring& species = L"",
                               unsigned int id1 = 0, unsigned int id2 = 0,
                               APrimalDinoCharacter* dinoPtr = nullptr, std::wstring* chatError = nullptr, AShooterPlayerController* authenticatedPc = nullptr)
    {
        if (g_charge_mode != L"plugin") return Msg(L"PurchaseModeUnavailableText");
        if (player.empty()) return L"读不到你的玩家名";
        if (trait.empty()) return L"词条名不对";
        if (tier < 0 || tier > 2) return L"层级只能是 0/1/2";
        return PluginBuyCore(player, trait, tier, dino, species, id1, id2, dinoPtr, chatError, authenticatedPc);
    }

    //  traitfix8e（P2-B）：扣费占位表（g_pending_charge）的管理侧观测 + 人工结清 ——
    //   复验 8d §3：恢复单被"队列满/易主复核"拦下时保留占位是 fail-closed 的安全选择，
    //   但该 key 在本进程内持续不可购买，源码里没有结清手段（P2 可用性缺口）。
    //   `Trait 占位`          ⇒ 列出当前占位（key / 占位数 / 在途笔数 / 关联订单号，能取到则带）
    //   `Trait 占位 清 <key>` ⇒ 显式移除该 key 的占位，写审计（谁清的、清了几个、关联订单）
    //   traitfix8g：清之前按队列项 + 分片搜索快照 + 已出队处理中项判在途，只要有任一笔就拒绝
    //   清除（复验 8e §5：清掉在途预占 ⇒ 同 key 新单照常预占 ⇒ 扣费重查只挡 cnt>1 ⇒ 双扣双发）；
    //   在途=0 才允许清。仍然【不做】任何自动过期 —— 自动过期 = 把 fail-closed 翻成 fail-open。
    void PendingChargeCmd(const std::wstring& tail, const std::wstring& caller, std::wstring& reply)
    {
        std::vector<std::wstring> tt;
        Split(Trim(tail), tt);
        const std::wstring who = caller.empty() ? L"（未带标识：服务端控制台/RCON）" : caller;
        if (!tt.empty() && (tt[0] == L"清" || _wcsicmp(tt[0].c_str(), L"qing") == 0 ||
                            _wcsicmp(tt[0].c_str(), L"clear") == 0))
        {
            if (tt.size() < 2) { reply = L"用法: Trait 占位 清 <key>（key 从 Trait 占位 列表原样复制）"; return; }
            const std::wstring pk = tt[1];
            //  traitfix8g：结清前判该 key 是否有活跃在途持有者；出队登记与搜索移交均原子可见。
            //   复验 8e §5 时序：若在扣费前清掉 A 的预占，同 key 的 B 可重新预占，扣费重查
            //   只挡 cnt>1 ⇒ A、B 都可能通过并造成双扣/重复发货尝试。现在队列、搜索快照、处理中
            //   任一在途数 >0 都拒绝清除；为 0 才允许删整 key 与 oid 映射。绝不做过期自动清除。
            //   锁序：g_push_mu → g_mu / g_search_pk_mu；Tick 出队与 StartSearch 标记移交一致，反向禁止。
            //   判定与清除在同一把 g_push_mu 里完成，预占（同样拿 g_push_mu）插不进来。
            std::vector<std::wstring> qHits;      // 在途队列项（拿得到的明细）
            bool searchHit = false;               // 分片搜索发货中
            int processingCnt = 0;                // 已出队执行中（只有数量，无订单明细）
            int cnt = 0;
            std::wstring oid;
            bool cleared = false;
            {
                std::lock_guard<std::mutex> lk(g_push_mu);
                {
                    std::lock_guard<std::mutex> lk2(g_mu);
                    for (size_t i = 0; i < g_jobs.size(); ++i)
                    {
                        const Job& qj = g_jobs[i];
                        if (qj.eos.empty()) continue;   // 没有占位键域的任务不可能是持有者
                        if (PendingKey(qj.eos, qj.trait, qj.id1, qj.id2) != pk) continue;
                        std::wstring line = L"队列任务 kind=" + std::to_wstring(qj.kind) +
                                            L" player=" + qj.player +
                                            L" trait=" + qj.trait + L"[" + std::to_wstring(qj.tier) + L"]" +
                                            L" id=" + std::to_wstring(qj.id1) + L":" + std::to_wstring(qj.id2) +
                                            L" order=" + (qj.order.empty() ? std::wstring(L"-") : qj.order);
                        if (qj.recover) line += L"（恢复补发单）";
                        qHits.push_back(line);
                    }
                }
                searchHit = SearchPkIs(pk);
                std::map<std::wstring, int>::const_iterator ip = g_pending_charge_processing.find(pk);
                if (ip != g_pending_charge_processing.end()) processingCnt = ip->second;
                std::map<std::wstring, int>::iterator it = g_pending_charge.find(pk);
                if (it != g_pending_charge.end() && it->second > 0)
                {
                    const int inflight = (int)qHits.size() + (searchHit ? 1 : 0) + processingCnt;
                    cnt = it->second;
                    if (inflight > 0)
                    {
                        //  在途 > 0 ⇒ 拒绝清除：占位原样保留（计数、oid 映射都不动）
                        std::map<std::wstring, std::wstring>::iterator io = g_pending_charge_oid.find(pk);
                        if (io != g_pending_charge_oid.end()) oid = io->second;
                        std::wstring rep = L"ERR: 该 key 还有 " + std::to_wstring(inflight) +
                                           L" 笔在途，不能清；等在途走完（或先处理那些单）再清";
                        for (size_t i = 0; i < qHits.size(); ++i)
                            rep += L"\n  在途[" + std::to_wstring(i + 1) + L"] " + qHits[i];
                        if (searchHit)
                            rep += L"\n  在途：分片搜索发货中 1 笔（订单明细拿不到，可用 Trait 查单/审计对）";
                        if (processingCnt > 0)
                            rep += L"\n  处理中 " + std::to_wstring(processingCnt) + L" 笔，明细拿不到";
                        if (cnt > inflight)
                            rep += L"\n  另有 " + std::to_wstring(cnt - inflight) +
                                   L" 笔持有者明细拿不到（滞留订单）";
                        rep += L"\n  关联订单=" + (oid.empty() ? std::wstring(L"-") : oid);
                        reply = rep;
                        AuditLog(L"占位人工结清拒绝 | 操作者=" + who + L" | key=" + pk +
                                 L" | 原因=该 key 还有 " + std::to_wstring(inflight) + L" 笔在途（队列 " +
                                 std::to_wstring(qHits.size()) + L" 笔" +
                                 (searchHit ? L"＋分片搜索 1 笔" : L"") +
                                 (processingCnt > 0 ? (std::wstring(L"＋处理中 ") + std::to_wstring(processingCnt) + L" 笔") : std::wstring()) +
                                 L"），不能清 | 占位数=" + std::to_wstring(cnt) +
                                 L" | 关联订单=" + (oid.empty() ? L"（未知）" : oid));
                        return;
                    }
                    //  在途 = 0 ⇒ 允许清（现有逻辑原样：删整 key + oid 映射）
                    g_pending_charge.erase(it);
                    std::map<std::wstring, std::wstring>::iterator io = g_pending_charge_oid.find(pk);
                    if (io != g_pending_charge_oid.end()) { oid = io->second; g_pending_charge_oid.erase(io); }
                    cleared = true;
                }
            }
            if (cleared)
            {
                AuditLog(L"占位人工结清 | 操作者=" + who + L" | key=" + pk + L" | 原占位数=" +
                         std::to_wstring(cnt) + L" | 在途任务=0（队列、搜索快照与处理中均无）| 关联订单=" +
                         (oid.empty() ? L"（未知）" : oid) +
                         L" | 口径=仅移除本进程扣费占位，未改订单日志；该 key 的 " + std::to_wstring(cnt) +
                         L" 笔持有者均不在队列、搜索或处理中（滞留订单），其发货/退款结局应已人工核对");
                reply = L"OK: cleared " + std::to_wstring(cnt) + L" pending charge(s), key=" + pk +
                        L" order=" + (oid.empty() ? L"-" : oid) +
                        L"（在途任务=0；这 " + std::to_wstring(cnt) +
                        L" 笔持有者均不在队列、搜索或处理中，明细拿不到 —— 清前其订单结局应已人工核对）";
            }
            else
            {
                AuditLog(L"占位人工结清拒绝 | 操作者=" + who + L" | key=" + pk +
                         L" | 原因=该 key 当前没有占位（已结清或 key 拼错）");
                reply = L"ERR: no pending charge for key=[" + pk + L"]";
            }
            return;
        }
        if (!tt.empty())
        {
            reply = L"用法: Trait 占位（列出当前扣费占位）  ／  Trait 占位 清 <key>（人工结清）";
            return;
        }
        std::vector<std::pair<std::wstring, int> > snap;
        std::map<std::wstring, std::wstring> oids;
        std::map<std::wstring, int> inflightCnt;   // traitfix8g：key → 在途笔数（队列+搜索+处理中）
        {
            std::lock_guard<std::mutex> lk(g_push_mu);
            for (std::map<std::wstring, int>::const_iterator it = g_pending_charge.begin();
                 it != g_pending_charge.end(); ++it)
                if (it->second > 0) snap.push_back(std::make_pair(it->first, it->second));
            oids = g_pending_charge_oid;
            //  traitfix8g：列表在途口径 = 队列项 + 分片搜索快照 + 已出队处理中项。
            {
                std::lock_guard<std::mutex> lk2(g_mu);
                for (size_t i = 0; i < g_jobs.size(); ++i)
                {
                    const Job& qj = g_jobs[i];
                    if (qj.eos.empty()) continue;
                    const std::wstring k = PendingKey(qj.eos, qj.trait, qj.id1, qj.id2);
                    if (g_pending_charge.find(k) != g_pending_charge.end()) ++inflightCnt[k];
                }
            }
            std::wstring spk;
            {
                std::lock_guard<std::mutex> lk3(g_search_pk_mu);
                spk = g_search_pk;
            }
            if (!spk.empty() && g_pending_charge.find(spk) != g_pending_charge.end())
                ++inflightCnt[spk];
            for (std::map<std::wstring, int>::const_iterator it = g_pending_charge_processing.begin();
                 it != g_pending_charge_processing.end(); ++it)
                if (g_pending_charge.find(it->first) != g_pending_charge.end())
                    inflightCnt[it->first] += it->second;
        }
        std::wstring out = L"pending charges: " + std::to_wstring(snap.size());
        size_t shown = 0;
        for (size_t i = 0; i < snap.size() && shown < 20; ++i, ++shown)
        {
            std::map<std::wstring, std::wstring>::const_iterator m = oids.find(snap[i].first);
            int inf = 0;
            std::map<std::wstring, int>::const_iterator f = inflightCnt.find(snap[i].first);
            if (f != inflightCnt.end()) inf = f->second;
            out += L"\n  [" + std::to_wstring(shown + 1) + L"] " + snap[i].first +
                   L" x" + std::to_wstring(snap[i].second) +
                   L" 在途" + std::to_wstring(inf) +
                   L" order=" + ((m != oids.end() && !m->second.empty()) ? m->second : std::wstring(L"-"));
            //  traitfix8f（条二）：订单号映射每 key 只登记一个值 ⇒ 同 key 多单时其余订单号列不出来，
            //   必须明写（不许为了好看把占位数写成 1；真实 count 恒按 xN 如实显示）
            if (snap[i].second > 1)
                out += L"（另有 " + std::to_wstring(snap[i].second - 1) +
                       L" 笔订单号未展开：每 key 只登记一个订单号）";
        }
        if (snap.size() > shown)
            out += L"\n  …（其余 " + std::to_wstring(snap.size() - shown) + L" 条未显示，结清照用 Trait 占位 清 <key>）";
        reply = out;
        return;
    }

    // testentry：自测运行器定义在文件后半段（ChatHandleBody 之后）⇒ 这里先前置声明
    void RunSelfTest(const std::wstring& filter, std::wstring& out);

    // ASCII 命令名 + 中文动作词（ArkApi 的 RCON 派发匹配不了非 ASCII 命令名，所以中文只能放在参数里）
    //  traitfix8b（8）：caller = 调用方标识（游戏内管理员 EOS / RCON 连接标记；空 = 老路径）——
    //   异步任务（kind 15~21）入队时带给执行体，执行体的回执据此打标，`Trait 结果` 按它认领
    void EnqueueDispatch(const std::wstring& rest, std::wstring& reply, const std::wstring& caller = L"")
    {
        std::vector<std::wstring> t;
        Split(Trim(rest), t);
        if (t.empty())
        {
            reply = HelpText();
            return;
        }

        const std::wstring a = t[0];
        std::wstring tail;
        for (size_t i = 1; i < t.size(); ++i)
        {
            if (i > 1) tail += L" ";
            tail += t[i];
        }

        // 动作词：英文 / 拼音 / 中文（中文只在游戏内控制台可用——ArkApi 的 RCON 通道是 ASCII-only）
        if (a == L"加" || a == L"添加" || a == L"add" || a == L"Add" || a == L"jia" || a == L"Jia")
            Enqueue(1, tail, reply);
        else if (a == L"删" || a == L"删除" || a == L"del" || a == L"Del" || a == L"shan" || a == L"Shan")
            Enqueue(2, tail, reply);
        else if (a == L"列表" || a == L"查看" || a == L"list" || a == L"List" || a == L"liebiao" || a == L"Liebiao")
            Enqueue(3, tail, reply);
        else if (a == L"订单" || a == L"dingdan" || a == L"order" || a == L"Order")
            Enqueue(5, tail, reply);   // 机器人下单：订单号 + 目标 + 词条 + 层级
        else if (a == L"礼包" || a == L"libao" || a == L"pack" || a == L"Pack")
            Enqueue(6, tail, reply);   // 词条礼包：目标 + 词条1,词条2,…
        else if (a == L"查单" || a == L"chadan" || a == L"query" || a == L"Query")
            Enqueue(7, tail, reply);   // 按订单号回查审计
        // ---- v1.24.0：点数流水（只读；同步返回，不进队列）----
        //   用法：Trait 流水 [条数 1-20]   ／   Trait 流水 <EOS ID> [条数]
        //   回执全 ASCII（RCON 通道只看得到 ASCII）：MM-DD HH:MM | 玩家前8位 | 项目 | 点数
        else if (a == L"流水" || a == L"liushui" || a == L"ledger" || a == L"Ledger")
        {
            std::vector<std::wstring> tt;
            Split(Trim(tail), tt);
            std::wstring who;
            int n = 10;
            for (size_t i = 0; i < tt.size(); ++i)
            {
                bool allDigits = !tt[i].empty();
                for (size_t k = 0; k < tt[i].size(); ++k)
                    if (tt[i][k] < L'0' || tt[i][k] > L'9') { allDigits = false; break; }
                if (allDigits) n   = _wtoi(tt[i].c_str());
                else           who = tt[i];
            }
            reply = LedgerTail(who, n);
            return;
        }
        else if (a == L"无敌" || a == L"wudi" || a == L"god" || a == L"God")
            Enqueue(11, tail, reply);  // v1.9.2 给玩家开无敌 + 无限状态
        else if (a == L"面板" || a == L"mianban" || a == L"panel" || a == L"Panel" || a == L"ui" || a == L"UI")
            Enqueue(12, tail, reply);  // v1.9.7 面板：给该玩家弹客户端对话框（面板地基）
        else if (a == L"龙" || a == L"龙列表" || a == L"long" || a == L"Long" || a == L"near" || a == L"Near")
            Enqueue(13, tail, reply);  // v1.11.0 附近已驯服的龙（距离/等级/名字/DinoID；带 zs = 结构化行）
        else if (a == L"面板文本" || a == L"paneltext" || a == L"paneltxt")
            SetPanelTextChunk(tail, reply);   // v1.9.8 机器人推送面板正文（同步处理，不进队列）
        // ---- v1.12.0 M4b：把"价目表"缓存下来，等玩家请求时下发给客户端 mod ----
        else if (a == L"缓存价目" || a == L"pricecache" || a == L"pricecache0")
        {
            //  价格同源收口（2026-10-07）：回执里带上"这次推来的价会不会被采纳"的判定
            reply = CacheShopPrice(tail);
            return;
        }
        // ---- v1.15.0：发放点数（没有 ArkShop 的服也能用；只注册在 RCON/控制台）----
        //   用法：Trait 设点数 <EOS ID> <点数>   /   Trait 加点 <EOS ID> <增量>
        else if (a == L"设点数" || a == L"sheDianShu" || a == L"shedianshu" ||
                 a == L"setpoints" || a == L"setpoint" ||
                 a == L"加点" || a == L"jiaDian" || a == L"jiadian" ||
                 a == L"addpoints" || a == L"addpoint")
        {
            std::vector<std::wstring> tt;
            Split(Trim(tail), tt);
            if (tt.size() < 2) { reply = L"用法: Trait 设点数 <EOS ID> <点数>  ／  Trait 加点 <EOS ID> <增量>"; return; }
            const std::wstring eos = tt[0];
            //  traitfix8b（2）：点数整串校验（StrictInt 允许负号 ⇒ 负数=扣点的语义照旧）；
            //   原来取前缀，"100x" 被静默当 100 点下发
            int n = 0;
            if (!StrictInt(tt[1], n))
            {
                reply = L"ERR: 点数必须是整数（可负 = 扣点），收到的是 [" + tt[1] + L"]";
                return;
            }
            const bool isAdd = (a == L"加点" || a == L"jiaDian" || a == L"jiadian" ||
                                a == L"addpoints" || a == L"addpoint");
            // points_mode=file ⇒ 直接改插件目录里的本地点数文件（零依赖；不碰引擎也不碰数据库
            //   ⇒ 保持同步返回不动，免得管理员白等一秒）
            if (g_shop_points_mode == L"file")
            {
                int now = 0;
                bool readFailed = false;   // traitfix8c（1）：读失败（文件未动）与扣成负数分开说清
                bool okf = false;
                if (isAdd)
                {
                    okf = FilePointsAdd(eos, n, &now, &readFailed);
                }
                else
                {
                    //  traitfix-hardening2（②a）：设点数 = 加"目标 - 现有"这个增量。用【宽整数】算差额 ——
                    //   原来 `n - FilePointsOf(eos)` 是 int 相减，n 可负、现有可达 INT_MAX ⇒ 有符号溢出 UB。
                    //   差额超出 int 可表示范围 ⇒ 明确拒绝（不静默回绕）。
                    const long long curLL = (long long)FilePointsOf(eos);
                    const long long deltaLL = (long long)n - curLL;
                    if (deltaLL < (long long)INT_MIN || deltaLL > (long long)INT_MAX)
                    {
                        reply = L"ERR: 目标点数与现有差额超出 int 范围（n=" + std::to_wstring(n) +
                                L" 现有=" + std::to_wstring(curLL) + L"）";
                        return;
                    }
                    okf = FilePointsAdd(eos, (int)deltaLL, &now, &readFailed);
                }
                reply = okf ? ((isAdd ? L"OK: added " : L"OK: set to ") + std::to_wstring(n) +
                               L" → now " + std::to_wstring(now) + L"  (file mode)")
                            : (readFailed ? L"ERR: 读 ZeroARKTrait-points.txt 失败（未写入，文件未动）"
                                          : L"ERR: file points update failed（会扣成负数？）");
                return;
            }
            //  线程修复（第二轮）：db 模式原来在【回调线程】里 Open/Exec 真连数据库
            //   （连不上的主机卡满 5 秒，且这条路径原来没有退避闸）。现在回调只把改点任务
            //   （kind=18，op=1=设点数 2=加点）入队，由 Tick 在游戏线程执行（见 RunPointsUpdateJob，
            //   里面接了 DbBackoffOpen/DbBackoffMark 退避闸），结果用 `Trait 结果` 取走。
            Job q;
            q.kind = 18;
            q.op = isAdd ? 2 : 1;
            q.player = eos;
            q.points = n;
            q.caller = caller;   // traitfix8b（8）：回执归发起方
            std::wstring qerr;
            if (!EnqueueJob(q, &qerr))   // traitfix4（R-14）：统一入队口，队列满即拒
            {
                reply = qerr;
                AuditLog(L"管理任务拒绝（队列已满） | kind=18(改点数) | eos=" + eos + L" | " + qerr);
                return;
            }
            Log::GetLog()->info("[ZeroARKTrait] points update queued: op={} eos={} n={}", q.op,
                                AsaApi::Tools::Utf8Encode(eos), n);
            reply = L"OK: points update queued (result -> Trait jieguo)";
            return;
        }
        // ---- v1.15.0：测试"插件自己读数据库"（不用等玩家上线）----
        //   用法：Trait 查点数 <EOS ID>     例：Trait 查点数 <你的EOS 32位hex>
        else if (a == L"查点数" || a == L"chaDianShu" || a == L"chadianshu" ||
                 a == L"dbpoints" || a == L"dbpoint" || a == L"getpoints" || a == L"getpoint")
        {
            const std::wstring eos = Trim(tail);
            if (eos.empty()) { reply = L"用法: Trait 查点数 <EOS ID>（mode=" + g_shop_points_mode + L"）"; return; }
            // file 模式 ⇒ 直接读本地点数文件
            if (g_shop_points_mode == L"file")
            {
                // 允许用角色名查（旧版按名字查恒回 0 —— file 表的键是 EOS）
                //   不是 32 位 hex 就当成角色名 ⇒ 经在线玩家映射出 EOS
                std::wstring key = eos;
                bool hex32 = (key.size() == 32);
                for (size_t i = 0; i < key.size() && hex32; ++i)
                {
                    const wchar_t c = key[i];
                    const bool okc = (c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f') || (c >= L'A' && c <= L'F');
                    if (!okc) hex32 = false;
                }
                if (!hex32)
                {
                    //  线程修复（第二轮）：这里要调 FindPlayer（引擎调用）⇒ 不能留在回调线程。
                    //   入队（kind=17，op=1），由 Tick 在游戏线程执行（见 RunPointsQueryJob），
                    //   结果用 `Trait 结果` 取走。
                    Job q;
                    q.kind = 17;
                    q.op = 1;
                    q.player = eos;
                    q.caller = caller;   // traitfix8b（8）：回执归发起方
                    std::wstring qerr;
                    if (!EnqueueJob(q, &qerr))   // traitfix4（R-14）：统一入队口，队列满即拒
                    {
                        reply = qerr;
                        AuditLog(L"管理任务拒绝（队列已满） | kind=17(查点数 file) | 目标=" + eos + L" | " + qerr);
                        return;
                    }
                    Log::GetLog()->info("[ZeroARKTrait] points query queued: op=1 name={}", AsaApi::Tools::Utf8Encode(eos));
                    reply = L"OK: query queued (result -> Trait jieguo)";
                    return;
                }
                // 参数本来就是 32 位 hex EOS ⇒ 只读本地文件，不碰引擎也不碰数据库
                //   ⇒ 保持同步返回不动，免得管理员白等一秒
                //  traitfix8b（4）/ traitfix8c（1）：先取值再判读失败标记（同 RunPointsQueryJob 的口径）
                const int ptsNow = FilePointsOf(key);
                if (FilePointsReadFailed())
                    reply = L"ERR: 读 ZeroARKTrait-points.txt 失败（已保留旧表）- 旧表 file points = " +
                            std::to_wstring(ptsNow);
                else
                    reply = L"OK: file points = " + std::to_wstring(ptsNow) + L"  (ZeroARKTrait-points.txt)";
                return;
            }
            //  线程修复（第二轮）：db 模式原来在【回调线程】里 FetchPointsFromDb 真连数据库
            //   （连不上的主机卡满 5 秒）。现在入队（kind=17，op=2），由 Tick 在游戏线程执行
            //   （见 RunPointsQueryJob），结果用 `Trait 结果` 取走。
            {
                Job q;
                q.kind = 17;
                q.op = 2;
                q.player = eos;
                q.caller = caller;   // traitfix8b（8）：回执归发起方
                std::wstring qerr;
                if (!EnqueueJob(q, &qerr))   // traitfix4（R-14）：统一入队口，队列满即拒
                {
                    reply = qerr;
                    AuditLog(L"管理任务拒绝（队列已满） | kind=17(查点数 db) | eos=" + eos + L" | " + qerr);
                    return;
                }
                Log::GetLog()->info("[ZeroARKTrait] points query queued: op=2 eos={}", AsaApi::Tools::Utf8Encode(eos));
                reply = L"OK: query queued (result -> Trait jieguo)";
            }
            return;
        }
        // ---- v1.15.0：删除某个点数记录（清测试残留 / 清理账号用）----
        else if (a == L"删点数" || a == L"shanDianShu" || a == L"shandianshu" ||
                 a == L"delpoints" || a == L"delpoint" || a == L"rmpoints")
        {
            const std::wstring eos = Trim(tail);
            if (eos.empty()) { reply = L"用法: Trait 删点数 <EOS ID>"; return; }
            // file 模式 ⇒ 从本地点数文件里删掉这条（不碰引擎也不碰数据库 ⇒ 保持同步返回不动）
            // traitfix7（修复2）：保存失败时回明确错误 —— 原来忽略保存成败，失败也报 "OK: deleted"，
            //   下次读文件该行复活。文案口径照"设点数/加点"那条（ERR: file points …）。
            if (g_shop_points_mode == L"file")
            {
                bool saveFailed = false;
                bool readFailed = false;   // traitfix8c（1）：读失败（文件未动）与保存失败分开说清
                if (FilePointsErase(eos, &saveFailed, &readFailed))
                    reply = L"OK: deleted file points row for " + eos;
                else if (readFailed)
                    reply = L"ERR: 读 ZeroARKTrait-points.txt 失败（未删除，文件未动）";
                else if (saveFailed)
                    reply = L"ERR: file points save failed（行未删除，磁盘满/权限问题？）";
                else
                    reply = L"OK: no such row in file (" + eos + L")";
                return;
            }
            //  线程修复（第二轮）：db 模式原来在【回调线程】里 Open/Exec 真连数据库
            //   （连不上的主机卡满 5 秒，且这条路径原来没有退避闸）。现在入队（kind=18，op=3），
            //   由 Tick 在游戏线程执行（见 RunPointsUpdateJob），结果用 `Trait 结果` 取走。
            {
                Job q;
                q.kind = 18;
                q.op = 3;
                q.player = eos;
                q.caller = caller;   // traitfix8b（8）：回执归发起方
                std::wstring qerr;
                if (!EnqueueJob(q, &qerr))   // traitfix4（R-14）：统一入队口，队列满即拒
                {
                    reply = qerr;
                    AuditLog(L"管理任务拒绝（队列已满） | kind=18(删点数) | eos=" + eos + L" | " + qerr);
                    return;
                }
                Log::GetLog()->info("[ZeroARKTrait] points update queued: op=3 eos={}", AsaApi::Tools::Utf8Encode(eos));
                reply = L"OK: points update queued (result -> Trait jieguo)";
            }
            return;
        }
        // ---- v1.16.2：查某个玩家的权限组 + 折扣 + 样例价（管理员排查 / 自测用）----
        //   用法：Trait 查折扣 <EOS ID>
        else if (a == L"查折扣" || a == L"chaZheKou" || a == L"chazhekou" ||
                 a == L"discount" || a == L"getdiscount")
        {
            const std::wstring eos = Trim(tail);
            if (eos.empty()) { reply = L"用法: Trait 查折扣 <EOS ID>"; return; }
            //  线程修复（第三轮）：这里原来直接调 PermGroups（要调 Permissions 插件的函数指针，
            //   内部连它的数据库）⇒ 阻塞操作不许留在回调线程。现在回调只把查折扣任务（kind=19）
            //   入队，由 Tick 在游戏线程执行（见 RunDiscountJob），结果原文写进结果信箱、
            //   用 `Trait 结果` 取走（行文与原同步回执逐字一致）。
            Job q;
            q.kind = 19;
            q.player = eos;
            q.caller = caller;   // traitfix8b（8）：回执归发起方
            std::wstring qerr;
            if (!EnqueueJob(q, &qerr))   // traitfix4（R-14）：统一入队口，队列满即拒
            {
                reply = qerr;
                AuditLog(L"管理任务拒绝（队列已满） | kind=19(查折扣) | eos=" + eos + L" | " + qerr);
                return;
            }
            Log::GetLog()->info("[ZeroARKTrait] discount query queued: eos={}", AsaApi::Tools::Utf8Encode(eos));
            reply = L"OK: discount query queued (result -> Trait jieguo)";
            return;
        }
        // ---- v1.15.0：看当前商店配置（价目/物种表/系数）----
        else if (a == L"商店状态" || a == L"shangDianZhuangTai" || a == L"shangdianzhuangtai" ||
                 a == L"shopinfo" || a == L"shopstatus" || a == L"dbstatus")
        {
            size_t fpCount = 0;
            { std::lock_guard<std::recursive_mutex> lk(g_fp_mu); fpCount = g_file_points.size(); }   // 线程修复：加锁读
            reply = L"mode=" + g_shop_points_mode
                  + L"  charge=" + g_charge_mode
                  + L"  prices=" + std::to_wstring(g_shop_price_table.size())
                  + L"  species=" + std::to_wstring(g_shop_species_table.size())
                  + L"  tier=" + std::to_wstring((int)g_shop_tier_coef[0]) + L"/"
                  + std::to_wstring(g_shop_tier_coef[1]) + L"/" + std::to_wstring(g_shop_tier_coef[2])
                  + L"  discounts=" + std::to_wstring(g_shop_discount_table.size()) + L"/" + g_shop_discount_mode
                  + L"  msgs=" + std::to_wstring(g_msgs.size()) + L"/" + g_msg_lang
                  + L"  traitlang=" + g_shop_trait_lang
                  + L"  ui=" + (g_ui_enabled ? L"1" : L"0")
                  + L" order=" + (g_order_enabled ? L"1" : L"0")
                  + L"  shopname=" + ((g_msgs.find(L"shop_name") != g_msgs.end()) ? g_msgs[L"shop_name"] : std::wstring(L"-"))
                  + (g_shop_points_mode == L"file"
                        ? (L"  file_points=" + std::to_wstring(fpCount) + L" (ZeroARKTrait-points.txt)")
                        : (L"  db=" + g_db_host + L"/" + g_db_name + L"/" + g_db_table));
            return;
        }
        // ---- v1.23.2（D）：只读预检（管理员排查"面板下单为什么被拒"用）----
        //   `Trait 预检 <玩家> <词条> [级别1/2/3] [id:<id1>:<id2>]`
        //   报告：选定/最近的龙 + 引擎的 CanTraitBeAdded 判决与原文原因 + 已堆叠数量 + 总量上限
        else if (a == L"预检" || a == L"yujian" || a == L"precheck" || a == L"PreCheck")
        {
            std::vector<std::wstring> tt;
            Split(Trim(tail), tt);
            if (tt.size() < 2) { reply = L"用法: Trait 预检 <玩家> <词条> [级别1/2/3] [id:<id1>:<id2>]"; return; }
            std::wstring tr;
            int tier = 0;
            //  traitfix8b（2）：方括号层级整串校验
            if (!ParseTraitToken(tt[1], tr, tier))
            {
                reply = L"ERR: 方括号层级只能是数字（0/1/2，对应面板 1/2/3 级），收到的是 " + tt[1] + L"，命令已拒绝";
                return;
            }
            if (tt.size() >= 3)
            {
                const std::wstring& t2 = tt[2];
                if (t2.compare(0, 3, L"id:") != 0)   // id: token 归下面的 id 解析，不当地级别校
                {
                    //  traitfix8c（4c）：级别只认 1/2/3 —— 写错的（含 "2oops" 这类）显式报错，
                    //   不再静默落回默认级别让管理员以为检的就是这个级别
                    if (t2 == L"1" || t2 == L"2" || t2 == L"3")
                    {
                        tier = _wtoi(t2.c_str()) - 1;
                        if (tier < 0) tier = 0;
                        if (tier > 2) tier = 2;
                    }
                    else
                    {
                        reply = L"ERR: 级别只能是 1/2/3（收到的是 " + t2 + L"），命令已拒绝";
                        return;
                    }
                }
            }
            tr = NormalizeTraitName(tr);
            unsigned int want1 = 0, want2 = 0;
            for (size_t i = 2; i < tt.size(); ++i)
            {
                if (tt[i].compare(0, 3, L"id:") != 0) continue;
                //  traitfix8d（4c）：形状 + 范围双校验 —— 面板千位分隔符（逗号、空格）照旧跳过、
                //   至多一个冒号；字母等非法字符、超范围值（每段 0..4294967295）一律明确拒绝。
                //   原来的"只挑数字再 _wtoi64"会把 id:12ab34 折叠成 1234、4294967297 回绕成 1，
                //   给出错误目标的预检结果。
                {
                    const std::wstring rest = tt[i].substr(3);
                    bool shapeOk = true, second = false;
                    for (size_t k = 0; k < rest.size(); ++k)
                    {
                        const wchar_t ch = rest[k];
                        if (ch == L':') { if (second) { shapeOk = false; break; } second = true; continue; }
                        if (ch == L',' || ch == L' ') continue;
                        if (ch >= L'0' && ch <= L'9') continue;
                        shapeOk = false; break;
                    }
                    std::wstring na, nb;
                    if (shapeOk)
                    {
                        bool secondP = false;
                        for (size_t k = 0; k < rest.size(); ++k)
                        {
                            const wchar_t ch = rest[k];
                            if (ch == L':') { secondP = true; continue; }
                            if (ch == L',' || ch == L' ') continue;
                            if (ch >= L'0' && ch <= L'9') { if (secondP) nb.push_back(ch); else na.push_back(ch); }
                        }
                    }
                    unsigned int a = 0, b = 0;
                    //  traitfix8e（P2-A）：`id:` 后带了非空 token ⇒ 首段必填；出现了冒号 ⇒ 次段也必填；
                    //   显式 ID 也不许是 0（执行体里 id1==0 会走"最近/已选的龙"= 静默换目标）。
                    //   原来 id::2 这类写法过了形状扫描、空首段被当"未指定"，预检给出另一只龙的结果
                    //   （复验 8d §4）。空值兼容只剩精确的 `id:`（未指定，行为不变）。
                    bool okSeg = shapeOk;
                    if (okSeg && !rest.empty())
                    {
                        if (na.empty() || !ParseDinoIdU32(na, a) || a == 0) okSeg = false;
                        if (okSeg && second && (nb.empty() || !ParseDinoIdU32(nb, b))) okSeg = false;
                    }
                    if (!okSeg)
                    {
                        reply = L"ERR: id 参数格式必须是 id:<DinoID1>[:<DinoID2>] —— `id:` 后那段不能为空、出现冒号则次段必填（每段 1..4294967295 的整数，0 也不行；`id:` 精确空值=未指定），收到的是 [" +
                                tt[i] + L"]，命令已拒绝（不会改用最近/已选的龙）";
                        return;
                    }
                    if (!na.empty())
                    {
                        want1 = a;
                        want2 = b;
                    }
                }
            }
            //  线程修复（第二轮）：预检原来一路在【回调线程】里调引擎（FindPlayer / FindDinoById /
            //   NearestDino / TraitDefs / GeneTraits_CanTraitBeAdded / …GetCountOfGeneTraitStacks… /
            //   …GetMaxAllowedTraits… / CountTraitsOnDino）。现在回调只把预检任务（kind=15）入队，
            //   由 Tick 在游戏线程执行（见 RunPrecheckJob），结果写进结果信箱、用 `Trait 结果` 取走。
            //   回执的字段与顺序不变，变的只是送达渠道（同步回执 → 信箱）。
            Job q;
            q.kind = 15;
            q.player = tt[0];
            q.trait = tr;
            q.tier = tier;
            q.id1 = want1;
            q.id2 = want2;
            q.caller = caller;   // traitfix8b（8）：回执归发起方
            std::wstring qerr;
            if (!EnqueueJob(q, &qerr))   // traitfix4（R-14）：统一入队口，队列满即拒
            {
                reply = qerr;
                AuditLog(L"管理任务拒绝（队列已满） | kind=15(预检) | 玩家=" + tt[0] + L" | " + qerr);
                return;
            }
            Log::GetLog()->info("[ZeroARKTrait] precheck queued: player={} trait={} tier={}",
                                AsaApi::Tools::Utf8Encode(q.player), AsaApi::Tools::Utf8Encode(q.trait), q.tier);
            reply = L"OK: precheck queued (result -> Trait jieguo)";
            return;
        }
        // ---- v1.13.0 M4c：把"在线玩家余额表"缓存下来（按玩家下发点数用）----
        // 客户端一开面板就主动"要一次数据"（mod 侧 Execute Console Command 触发）
        // 客户端一开面板就主动"要一次数据"（mod 侧 Execute Console Command 触发）
        //   为什么必须这样：插件无法知道"面板什么时候被建出来"⇒ 任何按时间推都会错过
        //   ⇒ 照 ArkShopUI 的 ROS_ 模式：由客户端主动要 （我们借现成的控制台通道）
        else if (a == L"推商店数据" || a == L"tuiShangDianShuJu" || a == L"tuishangdianshuju" ||
                 a == L"pushshopdata" || a == L"pushdata")
        {
            // 玩家名允许带空格 ⇒ 整段 tail 当名字，不再 Split 取第一个词
            //   为什么：Split 后 "Dark Knight" 只剩 "Dark"，而 FindPlayer 会退到
            //   FindPlayerFromCharacterName(非精确) ⇒ 可能认错人把数据推给别的玩家
            const std::wstring who = Trim(tail);
            if (who.empty()) { reply = L"用法: Trait 推商店数据 <玩家名>"; return; }
            //  线程修复（第二轮）：原来在【回调线程】里调 FindPlayer + GetEOSId（引擎调用）。
            //   现在回调只把推送任务（kind=16）入队，由 Tick 在游戏线程执行（见 RunPushShopJob），
            //   结果写进结果信箱、用 `Trait 结果` 取走。
            Job q;
            q.kind = 16;
            q.player = who;
            q.caller = caller;   // traitfix8b（8）：回执归发起方
            std::wstring qerr;
            if (!EnqueueJob(q, &qerr))   // traitfix4（R-14）：统一入队口，队列满即拒
            {
                reply = qerr;
                AuditLog(L"管理任务拒绝（队列已满） | kind=16(推商店数据) | 玩家=" + who + L" | " + qerr);
                return;
            }
            Log::GetLog()->info("[ZeroARKTrait] pushshop queued: player={}", AsaApi::Tools::Utf8Encode(who));
            reply = L"OK: push queued";
            return;
        }
        else if (a == L"缓存点数" || a == L"pointscache" || a == L"pointcache")
        {
            //  traitfix8b（2）：点数不是整数 ⇒ 回明确错误（原来 _wtoi 取前缀，"50x" 被静默存成 50）
            if (!CachePlayerPoints(tail))
            {
                reply = L"ERR: 点数必须是整数（用法: Trait 缓存点数 <角色名|EOS> <点数> 或 clear）";
                return;
            }
            size_t np = 0;
            { std::lock_guard<std::mutex> lk(g_push_mu); np = g_player_points.size() + g_player_points_eos.size(); }   // 线程修复：加锁读
            reply = L"OK: player points updated (" + std::to_wstring(np) + L")";
            return;
        }
        // ---- v1.23.21： 面板报价（主人定的口径：**价格一律由插件算，面板只显示**）----
        //   用法（客户端 mod 走 Execute Console Command 触发，和 `推商店数据` 同一条通道）：
        //     Trait 算价 <玩家> <词条> [级别1/2/3] [id:<DinoID1>:<DinoID2>]
        //   做的事：定位那只龙（优先显式 id）→ 用扣费的同一个 ComputePrice算实付
        //   → 把整句（龙名/词条/等级/价，全部插件口径）推回面板的 `Text_Selection`
        //   ⇒ 面板不再自己算 ⇒ "面板显示的数" 与 "实际扣的数" 永远同一个来源
        else if (a == L"算价" || a == L"suanjia" || a == L"price" || a == L"Price" ||
                 a == L"quote" || a == L"Quote")
        {
            std::vector<std::wstring> tt;
            Split(Trim(tail), tt);
            if (tt.size() < 2) { reply = L"用法: Trait 算价 <玩家> <词条> [级别1/2/3] [id:<id1>:<id2>]"; return; }
            // token 切法完全照抄 `买`（先摘 id:、再看尾部是不是级别、其余合并成玩家名）
            std::wstring idTok;
            {
                std::vector<std::wstring> keep;
                keep.reserve(tt.size());
                for (size_t i = 0; i < tt.size(); ++i)
                {
                    if (tt[i].compare(0, 3, L"id:") == 0) { idTok = tt[i]; continue; }
                    keep.push_back(tt[i]);
                }
                tt.swap(keep);
                if (tt.size() < 2) { reply = L"用法: Trait 算价 <玩家> <词条> [级别1/2/3] [id:<id1>:<id2>]"; return; }
            }
            //  级别只认 1/2/3 —— 越界数字不能被"名字合并"吞掉
            //   实测（2026-09-28 验收）：`买 123 迟钝 9 id:…` 被切成玩家="123 迟钝"、词条="9"
            //   ⇒ 报"面板没把龙 ID 带上来"（完全误导）⇒ 这里先明确拒掉
            if (tt.size() >= 3)
            {
                const std::wstring& lastTok = tt.back();
                bool allDigits = !lastTok.empty();
                for (size_t i = 0; i < lastTok.size(); ++i)
                    if (lastTok[i] < L'0' || lastTok[i] > L'9') { allDigits = false; break; }
                if (allDigits && lastTok != L"1" && lastTok != L"2" && lastTok != L"3")
                {
                    reply = L"ERR: 级别只能是 1/2/3（收到的是 " + lastTok + L"）";
                    return;
                }
            }
            {
                int tailCount = 1;
                if (tt.size() >= 3) { const std::wstring& lastTok = tt.back(); if (lastTok == L"1" || lastTok == L"2" || lastTok == L"3") tailCount = 2; }
                if ((int)tt.size() > tailCount + 1)
                {
                    const size_t paramFrom = tt.size() - (size_t)tailCount;
                    std::wstring nm = tt[0];
                    for (size_t i = 1; i < paramFrom; ++i) nm += L" " + tt[i];
                    std::vector<std::wstring> nt;
                    nt.push_back(nm);
                    for (size_t i = paramFrom; i < tt.size(); ++i) nt.push_back(tt[i]);
                    tt.swap(nt);
                }
            }
            std::wstring tr;
            int tier = 0;
            //  traitfix8b（2）：方括号层级整串校验
            if (!ParseTraitToken(tt[1], tr, tier))
            {
                reply = L"ERR: 方括号层级只能是数字（0/1/2，对应面板 1/2/3 级），收到的是 " + tt[1] + L"，命令已拒绝";
                return;
            }
            //  traitfix8b（2）：级别整串数字才当级别解析（3oops 不再被 _wtoi 当 3 级）
            if (tt.size() >= 3 && AllDigits(tt[2])) { tier = _wtoi(tt[2].c_str()) - 1; if (tier < 0) tier = 0; if (tier > 2) tier = 2; }
            tr = NormalizeTraitName(tr);

            unsigned int want1 = 0, want2 = 0;
            if (!idTok.empty())
            {
                //  traitfix8d（4c）：形状 + 范围双校验（与 Trait 预检 同口径）—— 非法字符 /
                //   超范围值明确拒绝，不再"只挑数字再 _wtoi64"折叠出错误目标的报价。
                const std::wstring rest = idTok.substr(3);
                bool shapeOk = true, second = false;
                for (size_t k = 0; k < rest.size(); ++k)
                {
                    const wchar_t ch = rest[k];
                    if (ch == L':') { if (second) { shapeOk = false; break; } second = true; continue; }
                    if (ch == L',' || ch == L' ') continue;
                    if (ch >= L'0' && ch <= L'9') continue;
                    shapeOk = false; break;
                }
                std::wstring na, nb;
                if (shapeOk)
                {
                    bool secondP = false;
                    for (size_t k = 0; k < rest.size(); ++k)
                    {
                        const wchar_t ch = rest[k];
                        if (ch == L':') { secondP = true; continue; }
                        if (ch == L',' || ch == L' ') continue;
                        if (ch >= L'0' && ch <= L'9') { if (secondP) nb.push_back(ch); else na.push_back(ch); }
                    }
                }
                unsigned int a = 0, b = 0;
                //  traitfix8e（P2-A）：与 Trait 预检 同口径 —— 非空 token 首段必填、冒号后次段必填、
                //   不许 0（id1==0 会被执行体当"未指定"改用选中/最近龙 = 静默换目标）。
                //   空值兼容只剩精确的 `id:`。原来 id::2 被当成没给 ID。
                bool okSeg = shapeOk;
                if (okSeg && !rest.empty())
                {
                    if (na.empty() || !ParseDinoIdU32(na, a) || a == 0) okSeg = false;
                    if (okSeg && second && (nb.empty() || !ParseDinoIdU32(nb, b))) okSeg = false;
                }
                if (!okSeg)
                {
                    reply = L"ERR: id 参数格式必须是 id:<DinoID1>[:<DinoID2>] —— `id:` 后那段不能为空、出现冒号则次段必填（每段 1..4294967295 的整数，0 也不行；`id:` 精确空值=未指定），收到的是 [" +
                            idTok + L"]，命令已拒绝（不会改用选中/最近的龙）";
                    return;
                }
                if (!na.empty()) want1 = a;
                if (!nb.empty()) want2 = b;
            }

            //  线程修复（问题二）：算价原来直接在【回调线程】里 FindPlayer / FindDinoById /
            //   GetSelection / NearestDino / ComputePrice，最后还经 PushPanelUi → PushShopPayload
            //   调 ProcessEvent（原 3897 行 → 2655 行）—— 跨线程调引擎函数，机器人敲这条命令
            //   可能把服务器搞崩。现在回调只把 quote 任务（kind=14）入队，由每秒 Tick 在
            //   游戏线程执行完整套动作（见 RunQuoteJob），结果照旧推到面板（异步回执）。
            Job q;
            q.kind = 14;
            q.player = tt[0];
            q.trait = tr;
            q.tier = tier;
            q.id1 = want1;
            q.id2 = want2;
            std::wstring qerr;
            if (!EnqueueJob(q, &qerr))   // traitfix4（R-14）：统一入队口，队列满即拒
            {
                reply = qerr;
                AuditLog(L"管理任务拒绝（队列已满） | kind=14(算价) | 玩家=" + tt[0] + L" | " + qerr);
                return;
            }
            reply = L"OK: quote queued (result -> panel)";
            return;
        }
        // ---- v1.10.0 游戏内下单：入队 / 拉取 / 回执 / 提示 ----
        else if (a == L"买" || a == L"mai" || a == L"buy" || a == L"Buy")
        {
            std::vector<std::wstring> tt;
            Split(Trim(tail), tt);
            if (tt.size() < 2) { reply = L"用法: Trait 买 <玩家> <词条> [级别1/2/3]"; return; }
            //  切 token 的正确顺序（v1.23.1 → v1.23.3 两次都栽在这里）
            //   ① 先把可选参数 `id:<id1>:<id2>`摘出来单独留着（它不该参与名字合并）
            //   ② 再看剩下的尾巴是不是级别 1/2/3⇒ 是就把它也留作参数
            //   ③ 其余全部 token 合并成一个"玩家名"（名字没空格时行为与旧版完全一致）
            //   实测教训：不摘 id ⇒ `买 玩家 词条 1 id:…` 会被切成名字="玩家 词条 1"、词条=id 串
            //   ⇒ 回一句"你当时不在线"，看着像掉线，其实解析全错 （2026-09-26 19:46 BUY diag 铁证）
            std::wstring idTok;
            {
                std::vector<std::wstring> keep;
                keep.reserve(tt.size());
                for (size_t i = 0; i < tt.size(); ++i)
                {
                    if (tt[i].compare(0, 3, L"id:") == 0) { idTok = tt[i]; continue; }   // 摘出可选参数
                    keep.push_back(tt[i]);
                }
                tt.swap(keep);
                if (tt.size() < 2) { reply = L"用法: Trait 买 <玩家> <词条> [级别1/2/3]"; return; }
            }
            //  级别只认 1/2/3 —— 越界数字不能被"名字合并"吞掉
            //   实测（2026-09-28 验收）：`买 123 迟钝 9 id:…` 被切成玩家="123 迟钝"、词条="9"
            //   ⇒ 报"面板没把龙 ID 带上来"（完全误导）⇒ 这里先明确拒掉
            if (tt.size() >= 3)
            {
                const std::wstring& lastTok = tt.back();
                bool allDigits = !lastTok.empty();
                for (size_t i = 0; i < lastTok.size(); ++i)
                    if (lastTok[i] < L'0' || lastTok[i] > L'9') { allDigits = false; break; }
                if (allDigits && lastTok != L"1" && lastTok != L"2" && lastTok != L"3")
                {
                    reply = L"ERR: 级别只能是 1/2/3（收到的是 " + lastTok + L"）";
                    return;
                }
            }
            {
                int tailCount = 1;
                if (tt.size() >= 3) { const std::wstring& lastTok = tt.back(); if (lastTok == L"1" || lastTok == L"2" || lastTok == L"3") tailCount = 2; }
                if ((int)tt.size() > tailCount + 1)
                {
                    const size_t paramFrom = tt.size() - (size_t)tailCount;
                    std::wstring nm = tt[0];
                    for (size_t i = 1; i < paramFrom; ++i) nm += L" " + tt[i];
                    std::vector<std::wstring> nt;
                    nt.push_back(nm);
                    for (size_t i = paramFrom; i < tt.size(); ++i) nt.push_back(tt[i]);
                    tt.swap(nt);
                }
            }
            if (!idTok.empty()) tt.push_back(idTok);   // 放回尾部 ⇒ 后面那段 id 解析原样可用
            std::wstring tr;
            int tier = 0;
            //  traitfix8b（2）：方括号层级整串校验
            if (!ParseTraitToken(tt[1], tr, tier))
            {
                reply = L"ERR: 方括号层级只能是数字（0/1/2，对应面板 1/2/3 级），收到的是 " + tt[1] + L"，命令已拒绝";
                return;
            }
            // 修正：这里的第 3 个参数是玩家看到的 1/2/3 级⇒ 内部 tier 要 -1 （原来直接赋值 ⇒ 差一级）
            //  traitfix8b（2）：级别整串数字才当级别解析（3oops 不再被 _wtoi 当 3 级）
            if (tt.size() >= 3 && AllDigits(tt[2])) { tier = _wtoi(tt[2].c_str()) - 1; if (tier < 0) tier = 0; if (tier > 2) tier = 2; }
            tr = NormalizeTraitName(tr);
            // 控制台来源（客户端 mod 调用）也要带上"该玩家选定 / 最近的龙 + 物种名 + DinoID"
            //   原来固定传 L"" ⇒ ComputePrice 拿不到物种名（按默认系数 ⇒ 少收钱）、jj.id1 为 0（发货定位不到指定龙）。
            //   这里的逻辑与聊天入口 `trait 买 <词条> [级别]` 完全一致 （符号都在本行之前声明）
            //  traitfix8h（4）：取数本体已搬进执行体（kind=21/22），回调不再声明 dino_c 等局部量
            // 允许显式指定恐龙 ID（客户端面板走这条路，不然只能退化用"最近那只"）：
            //   `Trait 买 <玩家> <词条> <级别> id:<DinoID1>:<DinoID2>`
            unsigned int want1 = 0, want2 = 0;
            //  traitfix8b（6）：① 从索引 2 起找 id:（级别可选 ⇒ 不带级别时 id: 落在索引 2，
            //   原来从 3 起找永远找不到 ⇒ 合法命令被"没给 ID"拒掉）；② 整段严格校验 ——
            //   只许数字/千位分隔符（逗号、空格）与恰好一个冒号，冒号两侧都得有数字；
            //   `id:abc123x:456` 这类一律整条拒绝（原来的"只挑数字"会把它折叠成 123:456，
            //   拿错误 ID 去发货——有归属校验兜底，但回执与审计全是错值）
            for (size_t i = 2; i < tt.size(); ++i)
            {
                if (tt[i].compare(0, 3, L"id:") != 0) continue;
                const std::wstring rest = tt[i].substr(3);
                bool shapeOk = true, second = false, hasA = false, hasB = false;
                for (size_t k = 0; k < rest.size(); ++k)
                {
                    const wchar_t ch = rest[k];
                    if (ch == L':')
                    {
                        if (second) { shapeOk = false; break; }   // 第二个冒号 ⇒ 形状不对
                        second = true;
                        continue;
                    }
                    if (ch == L',' || ch == L' ') continue;       // 面板千位分隔符/空格照旧跳过
                    if (ch >= L'0' && ch <= L'9') { if (second) hasB = true; else hasA = true; continue; }
                    shapeOk = false; break;                       // 字母/引号/其它 ⇒ 整条拒绝
                }
                if (!shapeOk || !second || !hasA || !hasB)
                {
                    reply = L"ERR: id 参数格式必须是 id:<DinoID1>:<DinoID2>（两段都是纯数字），收到的是 [" +
                            tt[i] + L"]，命令已拒绝";
                    AuditLog(L"下单拒绝（id 参数非法） | 玩家=" + tt[0] + L" | 收到=" + tt[i]);
                    return;
                }
                // 面板用 Format Text 拼 int 会自动加千位分隔符（`476,676,959`）
                //   ⇒ 只认数字字符，逗号/空格一律跳过；中间的 `:` 切两半
                {
                    std::wstring na, nb;
                    bool secondP = false;
                    for (size_t k = 0; k < rest.size(); ++k)
                    {
                        const wchar_t ch = rest[k];
                        if (ch == L':') { secondP = true; continue; }
                        if (ch >= L'0' && ch <= L'9') { if (secondP) nb.push_back(ch); else na.push_back(ch); }
                    }
                    //  traitfix8c（3）：逐位解析 + 范围检查 —— 超出 unsigned int 可表示范围
                    //   （每段 0..4294967295）整条拒绝，绝不回绕（原来 _wtoi64 截成低 32 位再
                    //   cast，"4294967297" 变成 1，可能指到另一只龙）。正常面板的 32 位数值不变。
                    bool rangeOk = true;
                    if (!na.empty() && !ParseDinoIdU32(na, want1)) rangeOk = false;
                    if (!nb.empty() && !ParseDinoIdU32(nb, want2)) rangeOk = false;
                    if (!rangeOk)
                    {
                        reply = L"ERR: id 数值超出可表示范围（每段 0..4294967295），收到的是 [" +
                                tt[i] + L"]，命令已拒绝";
                        AuditLog(L"下单拒绝（id 数值越界） | 玩家=" + tt[0] + L" | 收到=" + tt[i]);
                        return;
                    }
                }
            }
            if (idTok.empty())
            {
                reply = L"ERR: 必须指定生物 ID（格式: id:<DinoID1>:<DinoID2>），命令已拒绝";
                AuditLog(L"下单拒绝（未指定生物 ID） | 玩家=" + tt[0]);
                return;
            }
            if (want1 == 0)
            {
                reply = L"ERR: 生物 ID 无效（DinoID1 不能为 0），收到的是 [" + idTok + L"]，命令已拒绝";
                AuditLog(L"下单拒绝（id 无效） | 玩家=" + tt[0] + L" | 收到=" + idTok);
                return;
            }
            // `BUY diag` 诊断日志已摘（排查完毕后按主人要求清掉 —— 2026-09-28）
            //   想临时开回来：把下面三行注释放开即可
            //   std::wstring tk; for (size_t i = 0; i < tt.size(); ++i) tk += L"[" + tt[i] + L"]";
            //   Log::GetLog()->info("[ZeroARKTrait] BUY diag: ntok={} tokens={} trait=[{}] tier={} want={}:{}",
            //                       tt.size(), AsaApi::Tools::Utf8Encode(tk), AsaApi::Tools::Utf8Encode(tr), tier, want1, want2);
            //  线程修复（第三轮）：charge_mode=plugin ⇒ 下面整条链（FindPlayer / FindDinoById /
            //   GetSelection / NearestDino / EnqueueBuyReq 里的 ComputePrice / 引擎预检）全是
            //   引擎与数据库调用。现在回调只把买单参数入队（kind=21），由 Tick 在游戏线程执行
            //   （见 RunBuyJob → PluginBuyCore），结果写进结果信箱、用 `Trait 结果` 取走。
            //   涉及扣费：算价/预检/去重/扣费时机与原来完全一致，只是整体挪进游戏线程；
            //   面板单的失败原因仍会由执行体 Say 给玩家 + 搭 ||ERR| 回面板。
            //   traitfix8h（4）订正：机器人模式（charge_mode=bot/none）这条路径【会】碰引擎 ——
            //   原来同步路径里的引擎取数（FindPlayer / FindDinoById / GetSelection / NearestDino /
            //   DinoNameOnly / DinoSpecies / DinoID 字段）以及 EnqueueBuyReq 的归属校验全是
            //   引擎调用，不能留在 RCON/控制台回调线程。现在与 plugin 分支同口径：回调只把
            //   结果信箱、用 `Trait 结果` 取走。bot 模式语义不变：不扣费、目标单仍只进
            //   EnqueueBuyReq（机器人 `取单`/`单结` 照旧）。
            if (g_charge_mode == L"plugin")
            {
            Job q;
            q.kind = 21;
            q.player = tt[0];
            q.trait = tr;
            q.tier = tier;
            q.caller = caller;   // traitfix8b（8）：回执归发起方
            if (!idTok.empty())
                {
                    q.by_id = true;      // 显式带了 id ⇒ 执行体里不许退化到"最近的龙"
                    q.id1 = want1;
                    q.id2 = want2;
                    q.text = idTok;      // 拒单文案（pre_id_missing）要用面板拼的原串
                }
                std::wstring qerr;
                if (!EnqueueJob(q, &qerr))   // traitfix4（R-14）：统一入队口，队列满即拒
                {
                    reply = qerr;
                    AuditLog(L"管理任务拒绝（队列已满） | kind=21(买) | 玩家=" + tt[0] + L" | " + qerr);
                    return;
                }
                Log::GetLog()->info("[ZeroARKTrait] buy queued (plugin mode): player={} trait={} tier={} idTok={}",
                                    AsaApi::Tools::Utf8Encode(q.player), AsaApi::Tools::Utf8Encode(q.trait),
                                    q.tier, AsaApi::Tools::Utf8Encode(idTok));
                reply = L"OK: buy queued (result -> Trait jieguo)";
                return;
            }
            reply = Msg(L"PurchaseModeUnavailableText");
            return;
        }
        else if (a == L"取单" || a == L"qudan" || a == L"reqs" || a == L"Reqs" ||
                 a == L"单结" || a == L"danjie" || a == L"ack" || a == L"Ack" ||
                 a == L"单清" || a == L"qingdan" || a == L"clearreqs")
        {
            reply = L"ERR: bot purchase queue removed";
            return;
        }
        // ---- traitfix8e（P2-B）：扣费占位观测/人工结清（同步处理，不进队列、不碰引擎）----
        else if (a == L"占位" || a == L"zhanwei" || a == L"Zhanwei" || a == L"pending" || a == L"Pending")
        {
            PendingChargeCmd(tail, caller, reply);
            return;
        }
        else if (a == L"数据" || a == L"shuju" || a == L"data")
        {
            // v1.10.1：给未来的客户端 mod 用的**结构化数据通道** —— 以 `#ZS|` 前缀发到玩家聊天栏，
            // mod 解析后渲染进自己的面板、并把这些前缀消息在聊天栏隐藏（不刷屏）；机器人是唯一数据源。
            std::vector<std::wstring> tt;
            Split(Trim(tail), tt);
            if (tt.size() < 2) { reply = L"用法: Trait 数据 <玩家> <文本>（以 #ZS| 前缀发到该玩家聊天栏）"; return; }
            std::wstring body = Trim(tail.substr(tail.find(L' ') + 1));
            std::wstring out;
            for (size_t i = 0; i < body.size(); ++i)
            {
                if (body[i] == L'\\' && i + 1 < body.size() && body[i + 1] == L'n') { out += L'\n'; ++i; }
                else out += body[i];
            }
            //  线程修复（第三轮）：这里原来直接 FindPlayer + Say（引擎调用）⇒ 现在回调只把
            //   推送任务（kind=20，op=2）入队，由 Tick 在游戏线程执行（见 RunSayJob），
            //   #ZS| 前缀改在执行体里拼。结果写进结果信箱、用 `Trait 结果` 取走。
            Job q;
            q.kind = 20;
            q.op = 2;
            q.player = tt[0];
            q.text = out;
            q.caller = caller;   // traitfix8b（8）：回执归发起方
            std::wstring qerrD;
            if (!EnqueueJob(q, &qerrD))   // traitfix4（R-14）：统一入队口，队列满即拒
            {
                reply = qerrD;
                AuditLog(L"管理任务拒绝（队列已满） | kind=20(数据) | 玩家=" + tt[0] + L" | " + qerrD);
                return;
            }
            Log::GetLog()->info("[ZeroARKTrait] data push queued: player={} chars={}",
                                AsaApi::Tools::Utf8Encode(tt[0]), out.size());
            reply = L"OK: data queued (result -> Trait jieguo)";
            return;
        }
        else if (a == L"提示" || a == L"tishi" || a == L"say")
        {
            // 机器人让插件把一句话发到某个玩家屏幕上：`Trait 提示 <玩家> <文本>`（\n 会还原成换行）
            std::vector<std::wstring> tt;
            Split(Trim(tail), tt);
            if (tt.size() < 2) { reply = L"用法: Trait 提示 <玩家> <文本>"; return; }
            std::wstring body = Trim(tail.substr(tail.find(L' ') + 1));
            std::wstring out;
            for (size_t i = 0; i < body.size(); ++i)
            {
                if (body[i] == L'\\' && i + 1 < body.size() && body[i + 1] == L'n') { out += L'\n'; ++i; }
                else out += body[i];
            }
            //  线程修复（第三轮）：这里原来直接 FindPlayer + Say（引擎调用）⇒ 现在回调只把
            //   提示任务（kind=20，op=1）入队，由 Tick 在游戏线程执行（见 RunSayJob），
            //   结果写进结果信箱、用 `Trait 结果` 取走。
            Job q;
            q.kind = 20;
            q.op = 1;
            q.player = tt[0];
            q.text = out;
            q.caller = caller;   // traitfix8b（8）：回执归发起方
            std::wstring qerrS;
            if (!EnqueueJob(q, &qerrS))   // traitfix4（R-14）：统一入队口，队列满即拒
            {
                reply = qerrS;
                AuditLog(L"管理任务拒绝（队列已满） | kind=20(提示) | 玩家=" + tt[0] + L" | " + qerrS);
                return;
            }
            Log::GetLog()->info("[ZeroARKTrait] say queued: player={} chars={}",
                                AsaApi::Tools::Utf8Encode(tt[0]), out.size());
            reply = L"OK: say queued (result -> Trait jieguo)";
            return;
        }
        // ---- 线程修复（第二轮 kind 15~18，第三轮扩到 kind 15~21）：结果信箱 —— 取走执行体的结果行并清空信箱 ----
        //   纯内存读取：绝对不调引擎函数、不碰数据库，同步返回（RCON/控制台/聊天都能用）
        //  traitfix8b（8）：按调用方认领 —— 只取"无标识的旧行 + 自己的行"，并发 drain 不再串台；
        //   caller 为空（服务端控制台等拿不到发起人的场景）⇒ 取走全部（旧行为）
        else if (a == L"结果" || a == L"jieguo" || a == L"lastresult")
        {
            reply = MailboxDrain(caller);
            return;
        }
        // ---- testentry：受控测试入口（自测）。管理员专用 —— 与其它管理命令同门（CmdDispatch 的
        //   IsAdminCaller 闸门；RCON 通道本就是管理通道）。命名照本项目惯例给中文+拼音+英文三别名。
        //   用法：Trait 自测 [场景前缀]  /  zice  /  selftest
        else if (a == L"自测" || a == L"zice" || a == L"selftest")
        {
            RunSelfTest(tail, reply);
            return;
        }
        else
            reply = HelpText();   // 帮助 / help / bangzhu / 其它
    }

    // ------------------------------------------------- 玩家侧 UI（文字菜单，v1.5）
    // 玩家在聊天里输入 trait（或 词条）→ 屏幕上出编号菜单 → 回 `trait 1` 之类即可。
    // 设计原则：**整块菜单只读**（查词条 / 查订单 / 看词条名对照 / 用法），改词条仍只在管理侧。
    // 冷却表（玩家指针 → 上次查询时间）
    std::map<const void*, unsigned long long> g_chat_last;

    std::wstring MenuText()
    {
        return Msg(L"menu");
    }

    std::wstring TraitNameListText()
    {
        // v1.9.6：列**全部官方中文名**。内置表里同一个英文名可能有多条（第一条 = 官方名，后面是旧简称别名），
        // 这里按英文名去重 ⇒ 一次列全 51 条（旧简称不重复出现）。ARK 聊天栏可滚动查看。
        std::wstring s = L"词条中文名总表（中文=英文内部名）：";
        std::vector<std::wstring> seen;
        size_t n = 0;
        for (size_t i = 0; i < _countof(kTraitNames); ++i)
        {
            const std::wstring en = kTraitNames[i].en;
            bool dup = false;
            for (size_t k = 0; k < seen.size(); ++k)
                if (_wcsicmp(seen[k].c_str(), en.c_str()) == 0) { dup = true; break; }
            if (dup) continue;
            seen.push_back(en);
            s += L"\n  " + std::wstring(kTraitNames[i].cn) + L"=" + en;
            ++n;
        }
        s += L"\n（共 " + std::to_wstring(n) + L" 条；输入中文或英文都认，价格看机器人 /词条价）";
        return s;
    }

    // ============ testentry：聊天命令接收函数（把"解析/校验/决策"与"引擎取数"分开）============
    //   原来聊天回调 ChatQuery 把"从引擎拿玩家身份"与"解析命令、校验、入队、出只读回执"搅在
    //   一个函数里，且回调一进来就要求非空 Controller —— 没有真人玩家就没法单独测这些逻辑。
    //   现在把【不需要引擎】的那几条命令抽成这个接收函数：只吃【文本 + 玩家标识】，返回给玩家的
    //   回执。它不调用任何引擎函数（不 Say / 不 FindPlayer / 不 NearestDino / 不 GetSteamName），
    //   所以测试入口能用固定身份直接喂数据。
    //   返回 true  = 已消费这条命令（*reply 为回执，空串 = 已入队、无需即时回执）
    //   返回 false = 本函数不认（龙列表 / 查价 / 买 这三条需要引擎取数，交回 ChatQuery 处理）
    //   行为保证：ChatQuery 按改动前的同样顺序判定，未命中这三条时落到本函数 ⇒ 现有调用路径
    //   的行为与文案一字不变（空命令→菜单、1/查/列表、2、单、3、4/帮助、5/面板、选）。
    bool ChatHandleBody(const std::wstring& body, const std::wstring& player, std::wstring& reply, bool forChat = false, std::wstring* rawReply = nullptr)
    {
        if (body.empty()) { reply = MenuText(); return true; }

        if (body == L"1" || body == L"查" || body == L"列表")
        {
            Job j; j.kind = 3; j.player = player;
            if (j.player.empty()) { reply = Msg(L"no_player_name"); return true; }
            // v1.11.0：有选定就精确查那一只（按 DinoID 搜索），没选则维持"身边最近那只"
            DinoRef sel;
            if (GetSelection(j.player, sel)) { j.by_id = true; j.id1 = sel.id1; j.id2 = sel.id2; }
            std::wstring qerrC;
            if (!EnqueueJob(j, &qerrC))   // traitfix4（R-14）：统一入队口，队列满即拒
            {
                reply = qerrC;
                AuditLog(L"任务拒绝（队列已满） | kind=3(查词条·聊天) | 玩家=" + j.player);
                return true;
            }
            reply.clear();   // 已入队，无即时回执
            return true;
        }
        if (body == L"2")
        {
            reply = Msg(L"order_query_tip");
            return true;
        }
        if (body.size() >= 2 && body[0] == L'单')
        {
            reply = QueryAuditByOrder(Trim(body.substr(1)));
            if (forChat) { if (rawReply) *rawReply = reply; reply = ChatSafeValue(reply); }
            return true;
        }
        if (body == L"3") { reply = TraitNameListText(); return true; }
        if (body == L"4" || body == L"帮助" || body == L"help") { reply = MenuText(); return true; }
        if (body == L"5" || body == L"面板" || body == L"ui" || body == L"UI"
            || body.compare(0, 2, L"5 ") == 0)
        {
            // v1.9.7：面板（客户端对话框）。走任务队列 ⇒ 和其他任务一样在 Tick 里跑，安全。
            // v1.9.9：`trait 5 auto`（或 自动）= 用 bAutoClose 弹窗，免得玩家找不到关掉的办法。
            const bool auto_close = (body.find(L"auto") != std::wstring::npos)
                                    || (body.find(L"自动") != std::wstring::npos);
            Job j5; j5.kind = 12; j5.player = player; j5.tier = auto_close ? 1 : 0;
            if (j5.player.empty()) { reply = Msg(L"no_player_name"); return true; }
            std::wstring qerrP;
            if (!EnqueueJob(j5, &qerrP))   // traitfix4（R-14）：统一入队口，队列满即拒
            {
                reply = qerrP;
                AuditLog(L"任务拒绝（队列已满） | kind=12(面板·聊天) | 玩家=" + j5.player);
                return true;
            }
            reply.clear();
            return true;
        }
        // v1.11.0 选定要操作的龙：`trait 选 <序号>` / `trait 选 id:<DinoID1>[:<DinoID2>]` / `trait 选 0` 取消
        if (body.size() >= 1 && body[0] == L'选')
        {
            if (player.empty()) { reply = Msg(L"no_player_name"); return true; }
            const std::wstring arg = Trim(body.substr(1));
            if (arg.empty() || arg == L"?" || arg == L"帮助")
            {
                reply = Msg(L"sel_usage");
                return true;
            }
            if (arg == L"0" || arg == L"取消" || arg == L"清除" || arg == L"clear" || arg == L"Clear")
            {
                { std::lock_guard<std::mutex> lock(g_mu); g_sel.erase(player); }
                reply = Msg(L"sel_cancel");
                return true;
            }
            if (arg.size() > 3 && _wcsnicmp(arg.c_str(), L"id:", 3) == 0)
            {
                //  traitfix8d（4d）：id 段整串十进制 + UINT 范围校验 —— 选中值会被游戏内买单
                //   使用，非法值（夹字母 / 超 0..4294967295 回绕）明确拒绝，不再存进选中表。
                const std::wstring rest2 = arg.substr(3);
                const size_t colon2 = rest2.find(L':');
                unsigned int a = 0, b = 0;
                bool idOk = false;
                if (colon2 == std::wstring::npos)
                    idOk = ParseDinoIdU32(rest2, a);
                else
                    idOk = ParseDinoIdU32(rest2.substr(0, colon2), a) &&
                           ParseDinoIdU32(rest2.substr(colon2 + 1), b);
                if (!idOk)
                {
                    if (forChat && rawReply) *rawReply = L"ERR: id 参数必须是 0..4294967295 的整数（id:<DinoID1>[:<DinoID2>]），收到的是 [" + arg + L"]，未保存";
                    reply = L"ERR: id 参数必须是 0..4294967295 的整数（id:<DinoID1>[:<DinoID2>]），收到的是 [" + (forChat ? ChatSafeValue(arg) : arg) + L"]，未保存";
                    return true;
                }
                DinoRef r;
                r.id1 = a;
                r.id2 = (colon2 == std::wstring::npos) ? 0u : b;
                r.name = L"id:" + std::to_wstring(r.id1) + L":" + std::to_wstring(r.id2);
                { std::lock_guard<std::mutex> lock(g_mu); g_sel[player] = r; }
                reply = Msg(L"sel_ok", r.name);
                return true;
            }
            //  traitfix8b（2）：序号整串数字才认（1x 不再被 _wtoi 当 1 号选走）
            const int idx = AllDigits(arg) ? _wtoi(arg.c_str()) : 0;
            DinoRef pick;
            bool found = false;
            {
                std::lock_guard<std::mutex> lock(g_mu);
                const std::map<std::wstring, std::vector<DinoRef>>::iterator it = g_last_list.find(player);
                if (it != g_last_list.end() && idx >= 1 && (size_t)idx <= it->second.size())
                {
                    pick = it->second[(size_t)idx - 1];
                    found = true;
                }
                if (found) g_sel[player] = pick;
            }
            if (!found)
            {
                reply = Msg(L"sel_bad_index");
                return true;
            }
            if (forChat && rawReply) *rawReply = Msg(L"sel_ok_detail", pick.name, pick.species, std::to_wstring(pick.level), std::to_wstring(pick.id1) + L":" + std::to_wstring(pick.id2));
            reply = Msg(L"sel_ok_detail", forChat ? ChatSafeValue(pick.name) : pick.name, forChat ? ChatSafeValue(pick.species) : pick.species,
                        std::to_wstring(pick.level),
                        std::to_wstring(pick.id1) + L":" + std::to_wstring(pick.id2));
            return true;
        }
        return false;   // 龙 / 查价 / 买：需要引擎取数，交回 ChatQuery
    }

    // Candidate player-bound quote transport. No player name/EOS is accepted from text.
    // Engine/other-plugin handling is always forwarded, including the dedicated command.
    struct PendingUiQuote
    {
        FWeakObjectPtr controller{};
        std::wstring eos;
        std::uint64_t playerDataId = 0;
        QuoteUiProtocol::Request request;
        std::wstring error;
        unsigned long long accepted = 0;
    };
    std::mutex g_quote_ui_mu;
    std::vector<PendingUiQuote> g_quote_ui_pending;
    std::map<std::pair<int, int>, unsigned long long> g_quote_ui_last;
    std::map<std::pair<int,int>,unsigned long long> g_status_ui_last;
    void DiscardUiQuote(AShooterPlayerController* pc);
    std::atomic<bool> g_quote_ui_active{false};
    bool g_quote_ui_hook_registered = false;
    void (*g_origQuoteNetExec)(APrimalPlayerController*, AActor*, FName, FBPNetExecParams*) = nullptr;
    constexpr const char* kQuoteNetExecHook = "APrimalPlayerController.ServerProcessNetExecCommand_Implementation(AActor*,FName,FBPNetExecParams)";

    // Never fetch remote balance while replying on the game thread.
    bool UiPushCachedNow(AShooterPlayerController* pc,const std::wstring& eos,const std::wstring& body)
    {
        const auto owner=CurrentShopOwner(pc,TraitWorld::Resolve(pc));
        if(!owner.player || std::wstring(*pc->GetEOSId())!=eos) return false;
        std::wstring payload;
        {
            std::lock_guard<std::mutex> lock(g_push_mu);
            if(!ShopSession::Ready(g_shop_owners,g_last_pushed,eos,owner)) return false;
            payload=g_last_pushed.at(eos);
        }
        return PushShopPayload(pc,payload+L"||UI|"+body);
    }

    UiOrderJournal::Journal& UiPurchaseJournal()
    {
        static UiOrderJournal::Journal journal(AsaApi::Tools::Utf8Decode(
            AsaApi::Tools::GetCurrentDir() + "/ArkApi/Plugins/ZeroARKTrait/ZeroARKTrait-ui-orders.log"));
        return journal;
    }

    // Independent ledger: startup is fail-closed until an audited migration has
    // provisioned its initialized marker; never auto-create an empty guard.
    UiTargetAdmission::Table& UiTargetAdmissionTable() { static UiTargetAdmission::Table table; return table; }
    TargetGuardJournal::Journal& UiTargetGuard()
    {
        static TargetGuardJournal::Journal journal(AsaApi::Tools::Utf8Decode(
            AsaApi::Tools::GetCurrentDir() + "/ArkApi/Plugins/ZeroARKTrait/ZeroARKTrait-target-guard.log"));
        return journal;
    }
    bool CloseJobTargetGuard(const Job& j,bool terminalEvidence)
    {
        if(j.targetGuardOwner.empty()||j.id1==0)return false;
        TargetGuardJournal::TargetRecord r;r.owner=j.targetGuardOwner;r.kind=j.targetGuardKind;r.id1=j.id1;r.id2=j.id2;
        r.state=terminalEvidence?"RELEASED":"REVIEW";
        const auto result=UiTargetGuard().AdvanceTarget(r,terminalEvidence);
        if(result!=TargetGuardJournal::TargetResult::Ok)return false;
        if(terminalEvidence)UiTargetAdmissionTable().Release(j.id1,j.id2,j.targetGuardOwner);
        return true;
    }
    bool JobTargetGuardHeld(const Job& j)
    {
        if(j.targetGuardOwner.empty()||j.id1==0)return false;
        const auto scan=UiTargetGuard().Read();if(!scan.ok)return false;
        const auto it=scan.targets.find(j.targetGuardOwner);if(it==scan.targets.end())return false;
        const auto& r=it->second;
        return r.state=="HELD" && r.kind==j.targetGuardKind && r.id1==j.id1 && r.id2==j.id2;
    }
    std::uint64_t UiCurrentPlayerDataId(AShooterPlayerController* pc);
    void UiScheduleTerminalRefresh(AShooterPlayerController* pc,const std::wstring& eos,const std::wstring& qid);
    UiLegacyGate::Result UiCheckLegacy(const std::wstring& eos, const std::wstring& ownKey=L"", const std::wstring& ownOrder=L"");
    void HandleUiPurchaseRequest(AShooterPlayerController* pc, const std::wstring& token);
    void ReplyShopStatus(AShooterPlayerController* pc,const std::wstring& eosWide,const std::wstring& sid)
    {
        if (!g_quote_ui_active.load() || !pc || !pc->NetConnectionField().Get() ||
            eosWide.empty() || std::wstring(*pc->GetEOSId())!=eosWide ||
            !QuoteUiProtocol::RequestId(sid)) return;
        const std::string eos=AsaApi::Tools::Utf8Encode(eosWide);
        const auto scan = UiPurchaseJournal().Read();
        std::vector<std::string> open;
        std::wstring response = L"SID=" + sid, refreshQid;
        const bool capability = kUiPurchaseTransactionReady && g_ui_purchase_enabled && g_ui_enabled &&
                                g_order_enabled && g_charge_mode == L"plugin" && (g_shop_points_mode == L"db" || g_shop_points_mode == L"file") &&
                                UiCheckLegacy(std::wstring(*pc->GetEOSId())) == UiLegacyGate::Result::Clear;
        const std::wstring cap = capability ? L"|BUYCAP=1" : L"|BUYCAP=0";
        if (!UiOrderJournal::OpenFor(scan, eos, open))
            response += L"|SSTATE=UNAVAILABLE|OPENCOUNT=0|SCOPE=UI_V1" + cap;
        else if (open.empty()) {
            response += L"|SSTATE=CLEAR|OPENCOUNT=0|SCOPE=UI_V1" + cap;
            const auto last = scan.latestByEos.find(eos);
            if (last != scan.latestByEos.end() && UiOrderJournal::Terminal(last->second.state)) {
                refreshQid=AsaApi::Tools::Utf8Decode(last->second.qid);
                response += L"|LASTQID=" + refreshQid + L"|LASTSTATE=" + AsaApi::Tools::Utf8Decode(last->second.state) +
                            L"|LASTORDER=" + AsaApi::Tools::Utf8Decode(last->second.order) +
                            L"||UI|BALANCE=UNKNOWN|BALQID=" + refreshQid;
            }
        }
        else
            response += L"|SSTATE=BLOCKED|OPENCOUNT=" + std::to_wstring(open.size()) +
                        L"|SCOPE=UI_V1" + cap + L"|ORDER=" + AsaApi::Tools::Utf8Decode(open.front());
        const bool pushed=UiPushCachedNow(pc,eosWide,response);
        Log::GetLog()->debug("[ZeroARKTrait] quote_diag status_reply qid_ok={} qid_prefix={} qid_length={} cap={} pushed={}", true, AsaApi::Tools::Utf8Encode(sid.substr(0, 6)), sid.size(), capability, pushed);
        if(pushed&&!refreshQid.empty()&&kUiPurchaseTransactionReady)UiScheduleTerminalRefresh(pc,eosWide,refreshQid);
    }
    void Hook_QuoteNetExec(APrimalPlayerController* from, AActor* target, FName command, FBPNetExecParams* params)
    {
        const bool isQuoteDiag = command == FName("ZT_QUOTE_V1");
        const bool isBuy = command == FName("ZT_BUY_V1");
        const bool isStatus = command == FName("ZT_BUY_STATUS_V1");
        const bool diag = isQuoteDiag || isBuy || isStatus;
        const char* diagCommand = isQuoteDiag ? "ZT_QUOTE_V1" : (isBuy ? "ZT_BUY_V1" : "ZT_BUY_STATUS_V1");
        if (diag && Log::GetLog()->should_log(spdlog::level::debug)) {
            const bool gameThread = Globals::IsInGameThread();
            const int status = static_cast<int>(AsaApi::GetApiUtils().GetStatus());
            const int isa = gameThread && from ? (from->IsA(AShooterPlayerController::StaticClass()) ? 1 : 0) : -1;
            const int netNull = isa == 1 ? (static_cast<AShooterPlayerController*>(from)->NetConnectionField().Get() == nullptr ? 1 : 0) : -1;
            Log::GetLog()->debug("[ZeroARKTrait] quote_diag entry command={} active={} from_null={} target_eq_from={} params_null={} game_thread={} status={} isa={} net_null={} (minus_one=not_checked)", diagCommand, g_quote_ui_active.load(), from == nullptr, target == from, params == nullptr, gameThread, status, isa, netNull);
        }
        // SDK exposes the NetExec parameter through a pointer; ownership across the
        // original callback is unverified. Take an
        // owned, bounded snapshot before chaining: the original may mutate or release it.
        std::wstring snapshotBody;
        int snapshotLength = -1;
        bool snapshotShape = false;
        const bool snapshotEligible = diag && params && g_quote_ui_active.load() && from && target == from &&
            Globals::IsInGameThread() && AsaApi::GetApiUtils().GetStatus() == AsaApi::ServerStatus::Ready &&
            from->IsA(AShooterPlayerController::StaticClass()) &&
            static_cast<AShooterPlayerController*>(from)->NetConnectionField().Get() != nullptr;
        if (snapshotEligible) {
            const FString& field = params->StringParam1Field();
            snapshotLength = field.Len();
            snapshotShape = snapshotLength >= 1 && snapshotLength <= 256 &&
                params->IntArrayParam1Field().Num() == 0 && params->FloatArrayParam1Field().Num() == 0 &&
                params->ObjParam1Field().Get() == nullptr && params->ObjParam2Field().Get() == nullptr &&
                params->ObjParam3Field().Get() == nullptr && params->IntParam1Field() == 0 &&
                params->IntParam2Field() == 0 && params->IntParam3Field() == 0 &&
                params->FloatParam1Field() == 0.0f && params->FloatParam2Field() == 0.0f && params->FloatParam3Field() == 0.0f;
            if (snapshotShape) {
                snapshotShape = UiNetExecSnapshot::Capture(*field, snapshotLength, true, snapshotBody);
            }
        }
        // Never swallow another plugin's hook or the actor's original NetExec callback.
        if (g_origQuoteNetExec != nullptr) g_origQuoteNetExec(from, target, command, params);
        if (!g_quote_ui_active.load() || from == nullptr || target != from || params == nullptr) {
            if (diag) Log::GetLog()->info("[ZeroARKTrait] quote_diag reject command={} gate=active_from_target_params active={} from_null={} target_eq_from={} params_null={}", diagCommand, g_quote_ui_active.load(), from == nullptr, target == from, params == nullptr);
            return;
        }
        if (!Globals::IsInGameThread() || AsaApi::GetApiUtils().GetStatus() != AsaApi::ServerStatus::Ready) {
            if (diag) Log::GetLog()->info("[ZeroARKTrait] quote_diag reject command={} gate=thread_status", diagCommand);
            return;
        }
        if (!diag) return;
        if (!from->IsA(AShooterPlayerController::StaticClass())) { Log::GetLog()->info("[ZeroARKTrait] quote_diag reject command={} gate=isa", diagCommand); return; }
        auto* pc = static_cast<AShooterPlayerController*>(from);
        if (pc->NetConnectionField().Get() == nullptr) { Log::GetLog()->info("[ZeroARKTrait] quote_diag reject command={} gate=net_connection", diagCommand); return; }
        const int length = snapshotLength;
        if (!snapshotEligible || !snapshotShape) {
            Log::GetLog()->info("[ZeroARKTrait] quote_diag reject command={} gate=snapshot_shape length={} eligible={}", diagCommand, length, snapshotEligible);
            return;
        }
        Log::GetLog()->debug("[ZeroARKTrait] quote_diag passed_shape source=pre_orig command={} length={}", diagCommand, length);
        if (isBuy) { HandleUiPurchaseRequest(pc, snapshotBody); return; }
        if (isStatus) {
            const std::wstring& sid = snapshotBody;
            const bool sidOk = QuoteUiProtocol::RequestId(sid);
            if (!sidOk) { const int pos=UiRequestId::InvalidOffset(sid); const unsigned code=pos<0?0U:static_cast<unsigned>(sid[pos]); Log::GetLog()->info("[ZeroARKTrait] quote_diag reject command={} gate=RequestId qid_ok=false tokens=1 length={} invalid_offset={} codepoint=U+{:04X}", diagCommand, sid.size(), pos, code); return; }
            FWeakObjectPtr weak{}; weak = pc;
            const auto key = std::make_pair(weak.ObjectIndex, weak.ObjectSerialNumber);
            {
                std::lock_guard<std::mutex> lk(g_quote_ui_mu);
                const auto now = GetTickCount64();
                const auto it = g_status_ui_last.find(key);
                const bool hadPrevious = it != g_status_ui_last.end();
                const auto previous = hadPrevious ? it->second : 0ULL;
                const auto delta = hadPrevious ? now - previous : 0ULL;
                const bool allowed = QuoteFairQueue::Allow(g_status_ui_last, key, now);
                Log::GetLog()->debug("[ZeroARKTrait] quote_diag allow={} command={} now={} previous={} had_previous={} delta_ms={} qid_ok={} tokens=1", allowed, diagCommand, now, previous, hadPrevious, delta, sidOk);
                if (!allowed) return;
            }
            const std::wstring eosWide(*pc->GetEOSId());
            const auto owner=CurrentShopOwner(pc,TraitWorld::Resolve(pc));
            if (eosWide.empty() || !owner.player) return;
            const auto accepted=GetTickCount64();
            {
                std::lock_guard<std::mutex> lock(g_push_mu);
                if (!ShopSession::Ready(g_shop_owners,g_last_pushed,eosWide,owner)) {
                    if(g_ui_enabled) g_cold_status.Queue(eosWide,owner,sid,accepted);
                    return;
                }
                g_cold_status.Cancel(eosWide);
            }
            ReplyShopStatus(pc,eosWide,sid);
            return;
        }
        PendingUiQuote pending;
        pending.controller = pc;
        pending.accepted = GetTickCount64();
        const auto key = std::make_pair(pending.controller.ObjectIndex, pending.controller.ObjectSerialNumber);
        {
            std::lock_guard<std::mutex> lk(g_quote_ui_mu);
            const auto it = g_quote_ui_last.find(key);
            const bool hadPrevious = it != g_quote_ui_last.end();
            const auto previous = hadPrevious ? it->second : 0ULL;
            const auto delta = hadPrevious ? pending.accepted - previous : 0ULL;
            const bool allowed = QuoteFairQueue::Allow(g_quote_ui_last, key, pending.accepted);
            Log::GetLog()->debug("[ZeroARKTrait] quote_diag allow={} command={} now={} previous={} had_previous={} delta_ms={} qid_ok=not_checked tokens=not_checked", allowed, diagCommand, pending.accepted, previous, hadPrevious, delta);
            if (!allowed) return;
        }
        const std::wstring& body = snapshotBody;
        std::vector<std::wstring> tokens;
        Split(body, tokens);
        if (tokens.empty()) { Log::GetLog()->info("[ZeroARKTrait] quote_diag reject command={} gate=tokens_empty tokens=0 qid_ok=not_checked", diagCommand); return; }
        const bool qidOk = QuoteUiProtocol::RequestId(tokens[0]);
        if (!qidOk) { const int pos=UiRequestId::InvalidOffset(tokens[0]); const unsigned code=pos<0?0U:static_cast<unsigned>(tokens[0][pos]); Log::GetLog()->info("[ZeroARKTrait] quote_diag reject command={} gate=RequestId tokens={} qid_ok=false length={} invalid_offset={} codepoint=U+{:04X}", diagCommand, tokens.size(), tokens[0].size(), pos, code); return; }
        Log::GetLog()->debug("[ZeroARKTrait] quote_diag parsed command={} tokens={} qid_ok=true", diagCommand, tokens.size());
        pending.request.requestId = tokens[0];
        if (!QuoteUiProtocol::BodyBudget(body) || !QuoteUiProtocol::Parse(tokens, pending.request)) pending.error = L"BAD_REQUEST";
        pending.eos = std::wstring(*pc->GetEOSId());
        if (pending.eos.empty()) { Log::GetLog()->info("[ZeroARKTrait] quote_diag reject command={} gate=identity_empty tokens={} qid_ok=true", diagCommand, tokens.size()); return; }
        DiscardUiQuote(pc); // Supersede any earlier offer on this connection.
        pending.playerDataId=UiCurrentPlayerDataId(pc);
        if (!pending.playerDataId) { UiPushCachedNow(pc,pending.eos,QuoteUiProtocol::Reply(pending.request.requestId,L"UNAVAILABLE")); return; }
        const auto accepted = pending.accepted;
        const auto qid=pending.request.requestId;
        const auto account=pending.eos;
        bool enqueued=false;
        {
            std::lock_guard<std::mutex> lk(g_quote_ui_mu);
            const auto same = [](const PendingUiQuote& a, const PendingUiQuote& b) {
                return a.controller.ObjectIndex == b.controller.ObjectIndex && a.controller.ObjectSerialNumber == b.controller.ObjectSerialNumber;
            };
            enqueued=QuoteFairQueue::Enqueue(g_quote_ui_pending,std::move(pending),accepted,same);
        }
        if (!enqueued) UiPushCachedNow(pc,account,QuoteUiProtocol::Reply(qid,L"BUSY"));
    }

    // UI requests fail closed if a loaded world contains duplicate identifiers.
    APrimalDinoCharacter* FindUniqueUiDino(unsigned int id1, unsigned int id2, bool& duplicate)
    {
        duplicate = false;
        if (id1 == 0) return nullptr;
        UWorld* world = AsaApi::GetApiUtils().GetWorld();
        if (world == nullptr) return nullptr;
        TArray<AActor*> actors;
        UGameplayStatics::GetAllActorsOfClass(world, APrimalDinoCharacter::StaticClass(), &actors);
        APrimalDinoCharacter* found = nullptr;
        for (int i = 0; i < actors.Num(); ++i) {
            auto* d = static_cast<APrimalDinoCharacter*>(actors[i]);
            if (d == nullptr || d->DinoID1Field() != id1 || d->DinoID2Field() != id2) continue;
            if (found != nullptr) { duplicate = true; return nullptr; }
            found = d;
        }
        return found;
    }

    // The possessed pawn is the distance origin. Only a verified survivor supplies the identity.
    std::uint64_t UiCurrentPlayerDataId(AShooterPlayerController* pc)
    {
        return TraitWorld::Resolve(pc).id;
    }
    // One-use tickets bind a live controller, player record, target and exact offer.
    struct UiPurchaseTicket {
        FWeakObjectPtr controller{};
        FWeakObjectPtr target{};
        std::wstring eos;
        std::uint64_t playerDataId = 0;
        QuoteUiProtocol::Request request;
        int price = -1;
        unsigned long long issued = 0;
    };
    std::map<std::wstring, UiPurchaseTicket> g_ui_purchase_tickets;
    void DiscardUiQuote(AShooterPlayerController* pc)
    {
        FWeakObjectPtr weakPc{}; weakPc=pc;
        for (auto it = g_ui_purchase_tickets.begin(); it != g_ui_purchase_tickets.end();) {
            if (it->second.controller.ObjectIndex == weakPc.ObjectIndex &&
                it->second.controller.ObjectSerialNumber == weakPc.ObjectSerialNumber)
                it = g_ui_purchase_tickets.erase(it);
            else ++it;
        }
    }
    std::wstring IssueUiPurchaseTicket(AShooterPlayerController* pc, APrimalDinoCharacter* dino,
                                       const std::wstring& eos, const QuoteUiProtocol::Request& q, int price, std::uint64_t expectedPlayerDataId)
    {
        const auto playerDataId = UiCurrentPlayerDataId(pc);
        if (!UiPlayerIdentity::Matches(expectedPlayerDataId,playerDataId)) return L"";
        const auto now = GetTickCount64();
        for (auto it = g_ui_purchase_tickets.begin(); it != g_ui_purchase_tickets.end();) {
            if (now < it->second.issued || now - it->second.issued >= 30000 ||
                it->second.controller.Get() == nullptr || it->second.target.Get() == nullptr)
                it = g_ui_purchase_tickets.erase(it);
            else ++it;
        }
        DiscardUiQuote(pc);
        if (g_ui_purchase_tickets.size() >= 1024) return L"";
        unsigned char random[32];
        if (BCryptGenRandom(nullptr, random, sizeof(random), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) return L"";
        static const wchar_t hex[] = L"0123456789abcdef";
        std::wstring token; token.reserve(sizeof(random) * 2);
        for (unsigned char b : random) { token.push_back(hex[b >> 4]); token.push_back(hex[b & 15]); }
        UiPurchaseTicket ticket; ticket.controller = pc; ticket.target = dino; ticket.eos = eos;
        ticket.request = q; ticket.price = price; ticket.issued = now; ticket.playerDataId = playerDataId;
        if (!g_ui_purchase_tickets.emplace(token, std::move(ticket)).second) return L"";
        return token;
    }

    // Read-only legacy gate for the UI path. It never modifies the old recovery workflow.
    UiLegacyGate::Result UiCheckLegacy(const std::wstring& eos, const std::wstring& ownKey, const std::wstring& ownOrder)
    {
        const std::string eosUtf8 = AsaApi::Tools::Utf8Encode(eos);
        if (!UiLegacyGate::Safe(eosUtf8)) return UiLegacyGate::Result::Invalid;
        std::scoped_lock locks(g_orders_mu, g_push_mu);
        // Bot queue was removed; historical external work still needs manual reconciliation.
        if (!g_orders_nojournal.empty()) return UiLegacyGate::Result::Invalid;
        if(g_shop_points_mode==L"file"){
            const std::wstring points=AsaApi::Tools::Utf8Decode(AsaApi::Tools::GetCurrentDir()+"/ArkApi/Plugins/ZeroARKTrait/ZeroARKTrait-points.txt");
            if(GetFileAttributesW(points.c_str())==INVALID_FILE_ATTRIBUTES)return UiLegacyGate::Result::Invalid;
            if(GetFileAttributesW((points+L".ui-bak").c_str())!=INVALID_FILE_ATTRIBUTES||GetLastError()!=ERROR_FILE_NOT_FOUND)
                return UiLegacyGate::Result::Invalid;
        }
        const std::wstring prefix = eos + L"|";
        for (const auto& item : g_pending_charge) {
            if (item.second <= 0 || item.first.compare(0, prefix.size(), prefix) != 0) continue;
            const auto oid=g_pending_charge_oid.find(item.first);
            if(item.first==ownKey && item.second==1 && oid!=g_pending_charge_oid.end() && oid->second==ownOrder) continue;
            return UiLegacyGate::Result::Blocked;
        }
        HANDLE f = CreateFileW(OrdersFilePath().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f == INVALID_HANDLE_VALUE)
            return GetLastError() == ERROR_FILE_NOT_FOUND ? UiLegacyGate::Result::Clear : UiLegacyGate::Result::Invalid;
        LARGE_INTEGER n{};
        if (!GetFileSizeEx(f, &n) || n.QuadPart < 0 || n.QuadPart > 16777216) { CloseHandle(f); return UiLegacyGate::Result::Invalid; }
        std::string bytes(static_cast<size_t>(n.QuadPart), '\0'); DWORD got = 0;
        const BOOL ok = bytes.empty() || ReadFile(f, &bytes[0], static_cast<DWORD>(bytes.size()), &got, nullptr);
        const BOOL closed = CloseHandle(f);
        if (!ok || !closed || got != bytes.size()) return UiLegacyGate::Result::Invalid;
        return UiLegacyGate::Parse(bytes, eosUtf8);
    }

    bool UiTargetNear(AShooterPlayerController* pc, APrimalDinoCharacter* dino)
    {
        return TraitWorld::InPanel(pc,dino,g_cfg.list_radius);
    }

    std::string UiNewOrderId()
    {
        unsigned char random[16];
        if (BCryptGenRandom(nullptr, random, sizeof(random), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) return {};
        static const char hex[] = "0123456789abcdef";
        std::string id = "UI-";
        for (unsigned char b : random) { id.push_back(hex[b >> 4]); id.push_back(hex[b & 15]); }
        return id;
    }

    UiAsync::Dispatcher& UiMainDispatcher() { static UiAsync::Dispatcher d; return d; }
    UiAsync::Worker& UiIoWorker() { static UiAsync::Worker w; return w; }
    void PumpUiAsync() { if (kUiPurchaseTransactionReady) UiMainDispatcher().Pump(8); }

    struct UiDbSnapshot {
        std::string host,user,password,database,table,keycol,valcol,chargeSql,refundSql,balanceSql,ledgerCharge,ledgerRefund,ledgerCreate;
        int port=0; bool ledger=false,ledgerAutoCreate=false;
        int cost=0;   // t795u: pre-check only; the conditional chargeSql + affected==1 is still the guard
    };
    struct UiWorkContext {
        UiPurchaseTicket ticket; std::wstring trait,pointsMode,pendingKey,pointsPath,cachedPayload;
        std::string order,ledgerTarget; UiDbSnapshot db;
        int balance=0; bool hasBalance=false; bool legacyBlocked=false; bool ledgerReview=false; bool ledgerRefundNotice=false; std::atomic<bool> receiptSent{false};
    };
    bool UiWriteLedger(minimysql::Conn& conn,const UiDbSnapshot& db,bool refund,std::string* classification=nullptr)
    {
        std::string err;const std::string& sql=refund?db.ledgerRefund:db.ledgerCharge;
        if(conn.Exec(sql,err))return true;
        // Only a definite server ERR can safely be retried; lost acknowledgements remain ambiguous.
        if(DbAutoCreatePolicy::MayCreateLedger(db.ledgerAutoCreate) && err.compare(0,13,"server error:")==0 &&
           conn.Exec(db.ledgerCreate,err) && conn.Exec(sql,err))return true;
        if(classification) *classification=err.compare(0,13,"server error:")==0 ? "server_rejected" : "transport_or_unknown";
        return false;
    }
    UiTransaction::Outcome UiDbApply(const UiDbSnapshot& db, bool refund, int& balance, bool& hasBalance)
    {
        hasBalance=false;
        minimysql::Conn conn;std::string err;
        if(!conn.Open(db.host,db.port,db.user,db.password,db.database,err)) return UiTransaction::Outcome::NotCommitted;
        // t795u: same order as ChargePoints - check the balance before writing; no UPDATE sent => NotCommitted.
        if(!refund){
            std::string pre;int have=0;
            if(db.cost<=0||!conn.QueryOne(db.balanceSql,pre,err)||!ParseBalanceInt(pre,&have)||have<db.cost)
                return UiTransaction::Outcome::NotCommitted;
        }
        unsigned long long affected=0;
        if(!conn.Exec(refund?db.refundSql:db.chargeSql,affected,err))
            return (err=="not connected"||err.compare(0,13,"server error:")==0)
                ?UiTransaction::Outcome::NotCommitted:UiTransaction::Outcome::Unknown;
        const auto kind=UiDbAffected::Classify(affected);
        if(kind==UiDbAffected::Kind::Zero)return UiTransaction::Outcome::NotCommitted;
        if(kind!=UiDbAffected::Kind::One)return UiTransaction::Outcome::Unknown;
        std::string value;int parsed=0;
        const bool queryOk=conn.QueryOne(db.balanceSql,value,err);
        hasBalance=queryOk&&ParseBalanceInt(value,&parsed);
        if(hasBalance)balance=parsed;
        if(db.ledger){
            bool ledgerOk=false;
            if(queryOk) ledgerOk=UiWriteLedger(conn,db,refund);
            else {
                // Query transport may be desynchronised; use a fresh frozen connection.
                // Exactly one INSERT attempt; a lost acknowledgement is never retried.
                minimysql::Conn fresh;std::string ledgerErr;
                ledgerOk=fresh.Open(db.host,db.port,db.user,db.password,db.database,ledgerErr) &&
                         fresh.Exec(refund?db.ledgerRefund:db.ledgerCharge,ledgerErr);
            }
            if(!ledgerOk)Log::GetLog()->warn("[ZeroARKTrait] UI ledger insert not confirmed; manual audit may be required");
        }
        return UiTransaction::Outcome::Ok;
    }
    std::wstring UiLedgerIntentDir() {
        return AsaApi::Tools::Utf8Decode(AsaApi::Tools::GetCurrentDir() + "/ArkApi/Plugins/ZeroARKTrait/ledger-review");
    }
    bool UiFileLedger(const UiDbSnapshot& db,bool refund,const std::string& order)
    {
        if(!db.ledger)return true;
        minimysql::Conn conn;std::string err;
        if(!conn.Open(db.host,db.port,db.user,db.password,db.database,err)) {
            Log::GetLog()->warn("[ZeroARKTrait] UI ledger pending review: connect_failed order={}",order); return false;
        }
        std::string classification;
        if(!UiWriteLedger(conn,db,refund,&classification)) {
            Log::GetLog()->warn("[ZeroARKTrait] UI ledger pending review: {} order={}",classification,order); return false;
        }
        if(!UiLedgerIntent::Confirm(UiLedgerIntentDir(),order,refund)) {
            Log::GetLog()->warn("[ZeroARKTrait] UI ledger pending review: confirmation_write_failed order={}",order); return false;
        }
        return true;
    }
    // Called on game thread only; worker always uses the frozen snapshot for debit/refund.
    bool UiDbConfigStillSame(const UiWorkContext& c)
    {
        if(c.pointsMode!=L"db")return true;
        return Narrow(g_db_host)==c.db.host && g_db_port==c.db.port && Narrow(g_db_user)==c.db.user &&
               Narrow(g_db_pass)==c.db.password && Narrow(g_db_name)==c.db.database && Narrow(g_db_table)==c.db.table &&
               Narrow(g_db_key)==c.db.keycol && Narrow(g_db_val)==c.db.valcol;
    }
    void UiPostReply(const std::shared_ptr<UiWorkContext>& c, const wchar_t* state, bool includeBalance, bool includeOrder=true)
    {
        const std::wstring body=UiPurchaseProtocol::Reply(c->ticket.request.requestId,state,AsaApi::Tools::Utf8Decode(c->order),includeOrder);
        const bool balanceKnown=c->hasBalance;const int balance=c->balance;const std::wstring receiptState(state);
        UiMainDispatcher().Post([c,body,includeBalance,balanceKnown,balance,receiptState] {
            auto weak=c->ticket.controller;auto* obj=weak.Get();
            if(!obj || !static_cast<AShooterPlayerController*>(obj)->IsA(AShooterPlayerController::StaticClass()))return;
            auto* pc=static_cast<AShooterPlayerController*>(obj);
            if(!pc->NetConnectionField().Get()||std::wstring(*pc->GetEOSId())!=c->ticket.eos ||
               !UiPlayerIdentity::Matches(c->ticket.playerDataId,UiCurrentPlayerDataId(pc)))return;
            std::wstring payload=c->cachedPayload;
            std::wstring balanceSegment;
            if(includeBalance){
                const auto end=payload.find(L'|',7);
                if(balanceKnown&&payload.compare(0,7,L"POINTS|")==0&&end!=std::wstring::npos){
                    payload=payload.substr(0,7)+std::to_wstring(balance)+payload.substr(end);
                    balanceSegment=L"||UI|BALANCE=FRESH|BALQID="+c->ticket.request.requestId;
                } else balanceSegment=L"||UI|BALANCE=UNKNOWN|BALQID="+c->ticket.request.requestId;
            }
            PushShopPayload(pc,payload+L"||UI|"+body+balanceSegment);
            // Only the already-authenticated order owner gets the human receipt;
            // status queries and pending updates never send one.
            if (UiPurchaseReceipt::Claim(c->receiptSent, receiptState, true)) {
                const wchar_t* key=UiPurchaseReceipt::Key(receiptState);
                const std::wstring trait=UiPurchaseReceipt::SafeValue(DisplayTraitName(c->trait));
                const std::wstring order=UiPurchaseReceipt::SafeValue(AsaApi::Tools::Utf8Decode(c->order));
                SayRich(pc, Msg(key, trait, std::to_wstring(c->ticket.request.tier),
                                std::to_wstring(c->ticket.price), order), nullptr, false);
            }
        });
    }
    bool UiReadBalance(UiWorkContext& c)
    {
        if(c.pointsMode==L"file"){
            std::lock_guard<std::recursive_mutex> lock(g_fp_mu);
            return UiFilePoints::Balance(c.pointsPath,AsaApi::Tools::Utf8Encode(c.ticket.eos),c.balance);
        }
        if(c.pointsMode!=L"db")return false;
        minimysql::Conn conn;std::string err,value;int parsed=0;
        if(!conn.Open(c.db.host,c.db.port,c.db.user,c.db.password,c.db.database,err)||
           !conn.QueryOne(c.db.balanceSql,value,err)||!ParseBalanceInt(value,&parsed))return false;
        c.balance=parsed;return true;
    }
    void UiPostFreshBalance(const std::shared_ptr<UiWorkContext>& c)
    {
        const int balance=c->balance;
        UiMainDispatcher().Post([c,balance]{
            auto weak=c->ticket.controller;auto* obj=weak.Get();
            if(!obj||!static_cast<AShooterPlayerController*>(obj)->IsA(AShooterPlayerController::StaticClass()))return;
            auto* pc=static_cast<AShooterPlayerController*>(obj);
            if(!pc->NetConnectionField().Get()||std::wstring(*pc->GetEOSId())!=c->ticket.eos||g_shop_points_mode!=c->pointsMode||!UiDbConfigStillSame(*c)||
               !UiPlayerIdentity::Matches(c->ticket.playerDataId,UiCurrentPlayerDataId(pc)))return;
            std::wstring payload=c->cachedPayload;if(payload.compare(0,7,L"POINTS|")!=0)return;
            const auto end=payload.find(L'|',7);if(end==std::wstring::npos)return;
            payload=payload.substr(0,7)+std::to_wstring(balance)+payload.substr(end);
            PushShopPayload(pc,payload+L"||UI|BALANCE=FRESH|BALQID="+c->ticket.request.requestId);
        });
    }
    void UiScheduleTerminalRefresh(AShooterPlayerController* pc,const std::wstring& eos,const std::wstring& qid)
    {
        const auto currentPlayerDataId=UiCurrentPlayerDataId(pc);if(!currentPlayerDataId)return;
        auto c=std::make_shared<UiWorkContext>();c->ticket.controller=pc;c->ticket.eos=eos;c->ticket.request.requestId=qid;c->pointsMode=g_shop_points_mode;
        c->ticket.playerDataId=currentPlayerDataId;
        c->pointsPath=AsaApi::Tools::Utf8Decode(AsaApi::Tools::GetCurrentDir()+"/ArkApi/Plugins/ZeroARKTrait/ZeroARKTrait-points.txt");
        {std::lock_guard<std::mutex> lock(g_push_mu);auto it=g_last_pushed.find(eos);if(it==g_last_pushed.end())return;c->cachedPayload=it->second;}
        c->db.host=Narrow(g_db_host);c->db.port=g_db_port;c->db.user=Narrow(g_db_user);c->db.password=Narrow(g_db_pass);c->db.database=Narrow(g_db_name);
        c->db.table=Narrow(g_db_table);c->db.keycol=Narrow(g_db_key);c->db.valcol=Narrow(g_db_val);
        c->db.balanceSql="SELECT "+c->db.valcol+" FROM "+c->db.table+" WHERE "+c->db.keycol+" = "+SqlLit(eos,50);
        UiIoWorker().Enqueue([c]{if(UiReadBalance(*c))UiPostFreshBalance(c);});
    }

    // New UI path: all file/DB/WAL work runs on one bounded IO worker; only the
    // delivery callback dereferences Unreal objects, through the game-thread pump.
    void UiExecuteTransaction(AShooterPlayerController* pc, APrimalDinoCharacter* dino,
                              const UiPurchaseTicket& ticket)
    {
        const auto& q=ticket.request;UGeneTraitDefinitions* defs=TraitDefs();
        const std::wstring trait=NormalizeTraitName(q.trait);FString reason;
        const std::string traitUtf8=AsaApi::Tools::Utf8Encode(trait);
        if(!defs||ticket.price<=0||!defs->GeneTraits_CanTraitBeAdded(dino,FName(traitUtf8.c_str()),&reason,false)){
            UiPushCachedNow(pc,ticket.eos,L"QID="+q.requestId+L"|BSTATE=REJECTED");return;
        }
        const std::string order=UiNewOrderId();
        if(order.empty()){UiPushCachedNow(pc,ticket.eos,L"QID="+q.requestId+L"|BSTATE=UNAVAILABLE");return;}
        auto c=std::make_shared<UiWorkContext>();c->ticket=ticket;c->trait=trait;c->order=order;
        c->pointsMode=g_shop_points_mode;c->pendingKey=PendingKey(ticket.eos,trait,q.id1,q.id2);
        {std::lock_guard<std::mutex> lock(g_push_mu);auto it=g_last_pushed.find(ticket.eos);if(it!=g_last_pushed.end())c->cachedPayload=it->second;}
        if(c->cachedPayload.compare(0,7,L"POINTS|")!=0||c->cachedPayload.find(L'|',7)==std::wstring::npos){
            SayRich(pc,Msg(L"PurchaseUnavailableText"));return; // no transaction without a safe complete reply base
        }
        c->pointsPath=AsaApi::Tools::Utf8Decode(AsaApi::Tools::GetCurrentDir()+"/ArkApi/Plugins/ZeroARKTrait/ZeroARKTrait-points.txt");
        c->db.host=Narrow(g_db_host);c->db.port=g_db_port;c->db.user=Narrow(g_db_user);c->db.password=Narrow(g_db_pass);c->db.database=Narrow(g_db_name);
        const std::string tbl=Narrow(g_db_table),keycol=Narrow(g_db_key),valcol=Narrow(g_db_val),key=SqlLit(ticket.eos,50),cost=std::to_string(ticket.price);
        c->db.table=tbl;c->db.keycol=keycol;c->db.valcol=valcol;c->db.cost=ticket.price;
        c->db.chargeSql="UPDATE "+tbl+" SET "+valcol+" = "+valcol+" - "+cost+" WHERE "+keycol+" = "+key+" AND "+valcol+" >= "+cost;
        c->db.refundSql="UPDATE "+tbl+" SET "+valcol+" = "+valcol+" + "+cost+" WHERE "+keycol+" = "+key;
        c->db.balanceSql="SELECT "+valcol+" FROM "+tbl+" WHERE "+keycol+" = "+key;
        c->db.ledger=g_ledger_enabled&&!c->db.host.empty();c->db.ledgerAutoCreate=g_db_auto_create;
        if(c->pointsMode==L"file" && c->db.ledger) { try { const std::string table=Narrow(g_ledger_table); const auto part=[](const std::string& v){return std::to_string(v.size())+":"+v;};
          c->ledgerTarget=UiLedgerIntent::Fingerprint(part(c->db.host)+part(std::to_string(c->db.port))+part(c->db.database)+part(table)); } catch (...) { c->ledgerTarget.clear(); } }
        c->db.ledgerCreate=LedgerCreateDdl(Narrow(g_ledger_table));
        const std::string ledger="INSERT INTO `"+Narrow(g_ledger_table)+"` (`EosId`,`ItemName`,`ItemAmount`,`TotalPrice`,`ServersId`) VALUES ("+key+",";
        const std::string tag=SqlLit(ServerTag(),90);
        c->db.ledgerCharge=ledger+SqlLit(L"TRAIT-BUY "+AsaApi::Tools::Utf8Decode(order),180)+",1,-"+cost+","+tag+")";
        c->db.ledgerRefund=ledger+SqlLit(L"TRAIT-REFUND "+AsaApi::Tools::Utf8Decode(order),180)+",1,"+cost+","+tag+")";
        if(!UiTargetAdmissionTable().Reserve(q.id1,q.id2,c->order)){UiPushCachedNow(pc,ticket.eos,UiPurchaseProtocol::Reply(q.requestId,L"BUSY",L"",false));return;}
        bool reserved=false;{
            std::lock_guard<std::mutex> lock(g_push_mu);
            if(!g_pending_charge.count(c->pendingKey)||g_pending_charge[c->pendingKey]<=0){
                ++g_pending_charge[c->pendingKey];g_pending_charge_oid[c->pendingKey]=AsaApi::Tools::Utf8Decode(order);reserved=true;
            }
        }
        if(!reserved){UiTargetAdmissionTable().Release(q.id1,q.id2,c->order);UiPushCachedNow(pc,ticket.eos,L"QID="+q.requestId+L"|BSTATE=LEGACY_REVIEW");return;}
        const bool queued=UiIoWorker().Enqueue([c] {
            TargetGuardJournal::TargetRecord guard;
            guard.owner=c->order;guard.kind="UI";guard.id1=c->ticket.request.id1;guard.id2=c->ticket.request.id2;guard.state="HELD";
            const auto admission=UiTargetGuard().BeginTarget(guard);
            if(admission!=TargetGuardJournal::TargetResult::Ok){
                {std::lock_guard<std::mutex> lock(g_push_mu);auto it=g_pending_charge.find(c->pendingKey);if(it!=g_pending_charge.end()&&--it->second<=0){g_pending_charge.erase(it);g_pending_charge_oid.erase(c->pendingKey);}}
                UiTargetAdmissionTable().Release(guard.id1,guard.id2,c->order);
                UiPostReply(c,admission==TargetGuardJournal::TargetResult::Busy?L"BUSY":L"UNAVAILABLE",false,false);
                return; // guard conflict/unavailable: no UI journal or purchase side effects
            }
            struct Adapter final:UiTransaction::Adapter {
                std::shared_ptr<UiWorkContext> c;UiOrderJournal::Record rec;
                explicit Adapter(std::shared_ptr<UiWorkContext> x):c(std::move(x)){
                    rec.order=c->order;rec.eos=AsaApi::Tools::Utf8Encode(c->ticket.eos);rec.trait=AsaApi::Tools::Utf8Encode(c->trait);
                    rec.id1=c->ticket.request.id1;rec.id2=c->ticket.request.id2;rec.tier=c->ticket.request.tier;
                    rec.amount=static_cast<unsigned int>(c->ticket.price);rec.qid=AsaApi::Tools::Utf8Encode(c->ticket.request.requestId);
                }
                bool Write(const char* state) override {rec.state=state;return UiPurchaseJournal().Append(rec);}
                UiTransaction::Outcome Points(bool refund){
                    UiTransaction::Outcome out;
                    bool ledgerPrepared=false;
                    if(c->pointsMode==L"file" && c->db.ledger) {
                        try { ledgerPrepared=UiLedgerIntent::Prepare(UiLedgerIntentDir(),c->order,refund,c->ledgerTarget); } catch (...) { ledgerPrepared=false; }
                        if(!ledgerPrepared) {
                            c->ledgerReview=true; c->ledgerRefundNotice=refund;
                            try { Log::GetLog()->warn("[ZeroARKTrait] UI ledger pending review: intent_write_failed order={}",c->order); } catch (...) {}
                            if(!refund)return UiTransaction::Outcome::NotCommitted;
                        }
                    }
                    if(c->pointsMode==L"file"){
                        std::lock_guard<std::recursive_mutex> lock(g_fp_mu);
                        const auto r=UiFilePoints::Adjust(c->pointsPath,rec.eos,refund?c->ticket.price:-c->ticket.price,&c->balance);
                        c->hasBalance=r==UiFilePoints::Result::Ok;
                        out=r==UiFilePoints::Result::Ok?UiTransaction::Outcome::Ok:r==UiFilePoints::Result::NotCommitted?UiTransaction::Outcome::NotCommitted:UiTransaction::Outcome::Unknown;
                    } else out=UiDbApply(c->db,refund,c->balance,c->hasBalance);
                    if(c->pointsMode==L"file" && c->db.ledger && out==UiTransaction::Outcome::Ok && ledgerPrepared) {
                        bool ledgerOk=false; try { ledgerOk=UiFileLedger(c->db,refund,c->order); } catch (...) { ledgerOk=false; }
                        if(!ledgerOk) { c->ledgerReview=true; c->ledgerRefundNotice=refund; try { Log::GetLog()->warn("[ZeroARKTrait] UI ledger pending review: execution_unconfirmed order={}",c->order); } catch (...) {} }
                    }
                    if(c->pointsMode==L"file" && c->db.ledger && out!=UiTransaction::Outcome::Ok && ledgerPrepared) { c->ledgerReview=true; c->ledgerRefundNotice=refund; }
                    {std::lock_guard<std::mutex> lock(g_db_mu);g_db_points_cache.erase(c->ticket.eos);}
                    return out;
                }
                UiTransaction::Outcome Charge()override{
                    auto result=std::make_shared<UiTransaction::Outcome>(UiTransaction::Outcome::Unknown);
                    auto task=UiMainDispatcher().Post([ctx=c,result]{
                        auto pcWeak=ctx->ticket.controller,targetWeak=ctx->ticket.target;
                        auto* pcObj=pcWeak.Get();auto* targetObj=targetWeak.Get();
                        if(!pcObj||!static_cast<AShooterPlayerController*>(pcObj)->IsA(AShooterPlayerController::StaticClass())||!targetObj){*result=UiTransaction::Outcome::NotCommitted;return;}
                        auto* pc=static_cast<AShooterPlayerController*>(pcObj);bool duplicate=false;
                        auto* target=FindUniqueUiDino(ctx->ticket.request.id1,ctx->ticket.request.id2,duplicate);
                        const auto now=GetTickCount64();
                        if(now<ctx->ticket.issued||now-ctx->ticket.issued>=30000||duplicate||target!=targetObj||
                           pc->NetConnectionField().Get()==nullptr||std::wstring(*pc->GetEOSId())!=ctx->ticket.eos||
                           !UiPlayerIdentity::Matches(ctx->ticket.playerDataId,UiCurrentPlayerDataId(pc))||
                           !DinoOwnedByPlayer(pc,target,true)||!UiTargetNear(pc,target)||!g_ui_enabled||!g_ui_purchase_enabled||!g_order_enabled||g_charge_mode!=L"plugin"||
                           g_shop_points_mode!=ctx->pointsMode||!UiDbConfigStillSame(*ctx)||
                           ComputePrice(ctx->trait,ctx->ticket.request.tier-1,DinoBlueprint(target),ctx->ticket.eos)!=ctx->ticket.price){*result=UiTransaction::Outcome::NotCommitted;return;}
                        if(UiCheckLegacy(ctx->ticket.eos,ctx->pendingKey,AsaApi::Tools::Utf8Decode(ctx->order))!=UiLegacyGate::Result::Clear){ctx->legacyBlocked=true;*result=UiTransaction::Outcome::NotCommitted;return;}
                        auto* defs=TraitDefs();FString why;const std::string tn=AsaApi::Tools::Utf8Encode(ctx->trait);
                        if(!defs||!defs->GeneTraits_CanTraitBeAdded(target,FName(tn.c_str()),&why,false)){*result=UiTransaction::Outcome::NotCommitted;return;}
                        *result=UiTransaction::Outcome::Ok;
                    });
                    if(!UiMainDispatcher().Wait(task,std::chrono::seconds(15)))return UiTransaction::Outcome::NotCommitted;
                    return *result==UiTransaction::Outcome::Ok?Points(false):*result;
                }
                UiTransaction::Outcome Refund()override{return Points(true);}
                UiTransaction::Outcome Deliver()override{
                    auto result=std::make_shared<UiTransaction::Outcome>(UiTransaction::Outcome::Unknown);
                    auto task=UiMainDispatcher().Post([ctx=c,result]{
                        auto pcWeak=ctx->ticket.controller,targetWeak=ctx->ticket.target;
                        auto* pcObj=pcWeak.Get();auto* targetObj=targetWeak.Get();
                        if(!pcObj||!static_cast<AShooterPlayerController*>(pcObj)->IsA(AShooterPlayerController::StaticClass())||!targetObj){*result=UiTransaction::Outcome::NotCommitted;return;}
                        auto* pc=static_cast<AShooterPlayerController*>(pcObj);bool duplicate=false;
                        auto* target=FindUniqueUiDino(ctx->ticket.request.id1,ctx->ticket.request.id2,duplicate);
                        if(duplicate||target!=targetObj||pc->NetConnectionField().Get()==nullptr||std::wstring(*pc->GetEOSId())!=ctx->ticket.eos||
                           !UiPlayerIdentity::Matches(ctx->ticket.playerDataId,UiCurrentPlayerDataId(pc))||
                           !DinoOwnedByPlayer(pc,target,true)||!UiTargetNear(pc,target)||!g_ui_enabled||!g_ui_purchase_enabled||!g_order_enabled||g_charge_mode!=L"plugin"||
                           g_shop_points_mode!=ctx->pointsMode||!UiDbConfigStillSame(*ctx)||ComputePrice(ctx->trait,ctx->ticket.request.tier-1,DinoBlueprint(target),ctx->ticket.eos)!=ctx->ticket.price){*result=UiTransaction::Outcome::NotCommitted;return;}
                        auto* defs=TraitDefs();if(!defs){*result=UiTransaction::Outcome::NotCommitted;return;}
                        FString why;const std::string tn=AsaApi::Tools::Utf8Encode(ctx->trait);
                        if(!defs->GeneTraits_CanTraitBeAdded(target,FName(tn.c_str()),&why,false)){*result=UiTransaction::Outcome::NotCommitted;return;}
                        *result=defs->GeneTraits_AddInstanceOfGeneTraitIfPossible(target,FName(tn.c_str()),ctx->ticket.request.tier-1,&why)
                            ?UiTransaction::Outcome::Ok:UiTransaction::Outcome::Unknown;
                    });
                    // False means no task, or cancellation before started; the engine was never invoked.
                    if(!UiMainDispatcher().Wait(task,std::chrono::seconds(15)))return UiTransaction::Outcome::NotCommitted;
                    return *result;
                }
                void Pending()override{UiPostReply(c,L"PENDING",false);}
            } adapter(c);
            const auto outcome=UiTransaction::Run(adapter);
            // UI journal terminal is durable before target release. Any ambiguity
            // leaves HELD/REVIEW blocking this target until reconciliation.
            bool terminalEvidence=false;
            if(outcome!=UiTransaction::Result::Review){
                const auto scan=UiPurchaseJournal().Read();
                if(scan.ok){const auto it=scan.orders.find(c->order);if(it!=scan.orders.end()){
                    const auto& r=it->second;const char* expected=outcome==UiTransaction::Result::Delivered?"DELIVERED":outcome==UiTransaction::Result::Refunded?"REFUNDED":"REJECTED";
                    terminalEvidence=r.state==expected && r.id1==guard.id1 && r.id2==guard.id2 &&
                        r.eos==AsaApi::Tools::Utf8Encode(c->ticket.eos) && r.qid==AsaApi::Tools::Utf8Encode(c->ticket.request.requestId);
                }}
            }
            guard.state=terminalEvidence?"RELEASED":"REVIEW";
            const auto guardAdvance=UiTargetGuard().AdvanceTarget(guard,terminalEvidence);
            if(guardAdvance==TargetGuardJournal::TargetResult::Ok && terminalEvidence)
                UiTargetAdmissionTable().Release(guard.id1,guard.id2,c->order);
            if(guardAdvance!=TargetGuardJournal::TargetResult::Ok)
                Log::GetLog()->warn("[ZeroARKTrait] target guard transition not confirmed; target remains blocked or requires review");
            const wchar_t* state=outcome==UiTransaction::Result::Delivered?L"DELIVERED":outcome==UiTransaction::Result::Refunded?L"REFUNDED":outcome==UiTransaction::Result::Rejected?(c->legacyBlocked?L"LEGACY_REVIEW":L"REJECTED"):L"REVIEW";
            if(outcome!=UiTransaction::Result::Review){
                std::lock_guard<std::mutex> lock(g_push_mu);auto it=g_pending_charge.find(c->pendingKey);
                if(it!=g_pending_charge.end()&&--it->second<=0){g_pending_charge.erase(it);g_pending_charge_oid.erase(c->pendingKey);}
            }
            AuditLog(L"UI购买 | 订单="+AsaApi::Tools::Utf8Decode(c->order)+L" | EOS="+c->ticket.eos+L" | 结局="+state);
            const bool terminal=outcome==UiTransaction::Result::Delivered||outcome==UiTransaction::Result::Refunded;
            UiPostReply(c,state,terminal||outcome==UiTransaction::Result::Review);
            if(c->ledgerReview && terminal) UiMainDispatcher().Post([c]{
                auto* obj=c->ticket.controller.Get();
                if(!obj || !static_cast<AShooterPlayerController*>(obj)->IsA(AShooterPlayerController::StaticClass()))return;
                auto* pc=static_cast<AShooterPlayerController*>(obj);
                if(!pc->NetConnectionField().Get() || std::wstring(*pc->GetEOSId())!=c->ticket.eos || !UiPlayerIdentity::Matches(c->ticket.playerDataId,UiCurrentPlayerDataId(pc)))return;
                auto it=g_msgs.find(L"UiLedgerReview");
                const std::wstring text=it==g_msgs.end() ? (g_msg_lang==L"en" ? L"Transaction processed; ledger needs administrator review." : L"交易已处理；账本需要管理员核对。") : it->second;
                SayRich(pc,text,nullptr,false);
            });
            if(terminal&&!c->hasBalance&&UiReadBalance(*c))UiPostFreshBalance(c);
        }, [c] {
            // Not started: no intent and no debit occurred; release the admission reservation.
            UiTargetAdmissionTable().Release(c->ticket.request.id1,c->ticket.request.id2,c->order);
            std::lock_guard<std::mutex> lock(g_push_mu);auto it=g_pending_charge.find(c->pendingKey);
            if(it!=g_pending_charge.end()&&--it->second<=0){g_pending_charge.erase(it);g_pending_charge_oid.erase(c->pendingKey);}
        });
        if(!queued){
            UiTargetAdmissionTable().Release(q.id1,q.id2,c->order);
            {std::lock_guard<std::mutex> lock(g_push_mu);auto it=g_pending_charge.find(c->pendingKey);if(it!=g_pending_charge.end()&&--it->second<=0){g_pending_charge.erase(it);g_pending_charge_oid.erase(c->pendingKey);}}
            UiPushCachedNow(pc,ticket.eos,L"QID="+q.requestId+L"|BSTATE=UNAVAILABLE");
        }
    }

    // One-shot, bound confirmation. The transaction is still gated at every irreversible boundary.
    void HandleUiPurchaseRequest(AShooterPlayerController* pc, const std::wstring& token)
    {
        if (token.size() != 64) return;
        for (wchar_t c : token) if (!((c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f'))) return;
        auto it = g_ui_purchase_tickets.find(token);
        if (it == g_ui_purchase_tickets.end()) return;
        FWeakObjectPtr weakPc{}; weakPc = pc;
        if (it->second.controller.ObjectIndex != weakPc.ObjectIndex ||
            it->second.controller.ObjectSerialNumber != weakPc.ObjectSerialNumber ||
            it->second.controller.Get() != pc || it->second.eos != std::wstring(*pc->GetEOSId())) return;
        UiPurchaseTicket ticket = it->second;
        g_ui_purchase_tickets.erase(it); // One-shot before any potential transaction action.
        auto reply = [&](const wchar_t* state) {
            UiPushCachedNow(pc,ticket.eos,L"QID=" + ticket.request.requestId + L"|BSTATE=" + state);
        };
        if (!UiPlayerIdentity::Matches(ticket.playerDataId,UiCurrentPlayerDataId(pc))) return;
        const auto now = GetTickCount64();
        if (now < ticket.issued || now - ticket.issued >= 30000) { reply(L"EXPIRED"); return; }
        if (g_charge_mode != L"plugin" || (g_shop_points_mode != L"db" && g_shop_points_mode != L"file")) { reply(L"MODE_UNAVAILABLE"); return; }
        if (!g_order_enabled) { reply(L"UNAVAILABLE"); return; }
        if (UiCheckLegacy(ticket.eos) != UiLegacyGate::Result::Clear) { reply(L"LEGACY_REVIEW"); return; }
        bool duplicate = false;
        APrimalDinoCharacter* dino = FindUniqueUiDino(ticket.request.id1, ticket.request.id2, duplicate);
        if (duplicate || dino == nullptr || ticket.target.Get() != dino) { reply(L"TARGET_INVALID"); return; }
        if (!DinoOwnedByPlayer(pc, dino, true)) { reply(L"NOT_OWNED"); return; }
        if (!UiTargetNear(pc, dino)) { reply(L"TOO_FAR"); return; }
        const auto& q = ticket.request;
        const int current = ComputePrice(NormalizeTraitName(q.trait), q.tier - 1, DinoBlueprint(dino), ticket.eos);
        if (current < 0 || current != ticket.price) { reply(L"PRICE_CHANGED"); return; }
        if (!kUiPurchaseTransactionReady || !g_ui_purchase_enabled) { reply(L"UNAVAILABLE"); return; }
        UiExecuteTransaction(pc, dino, ticket);
    }

    void PumpQuoteUi()
    {
        if (!g_quote_ui_active.load() || !Globals::IsInGameThread()) return;
        std::vector<PendingUiQuote> batch;
        {
            std::lock_guard<std::mutex> lk(g_quote_ui_mu);
            batch = QuoteFairQueue::Take(g_quote_ui_pending);
        }
        if (batch.empty()) return;
        size_t skipped = 0;
        TraitWorld::QuoteBatch lookup;
        for (const auto& k : batch) if (k.error.empty()) lookup.Want(k.request.id1,k.request.id2);
        const auto collect = [](TraitWorld::QuoteBatch& selected) {
            UWorld* world=AsaApi::GetApiUtils().GetWorld();
            if (!world) return;
            TArray<AActor*> actors;
            UGameplayStatics::GetAllActorsOfClass(world,APrimalDinoCharacter::StaticClass(),&actors);
            for (int i=0;i<actors.Num();++i)
                selected.Observe(static_cast<APrimalDinoCharacter*>(actors[i]));
        };
        for (auto& queued : batch)
        {
            if (GetTickCount64() - queued.accepted > 5000) { ++skipped; continue; }
            UObject* live = queued.controller.Get();
            if (live == nullptr) { ++skipped; continue; } // Weak serial also rejects controller address reuse.
            auto* pc = static_cast<AShooterPlayerController*>(live);
            if (pc->NetConnectionField().Get() == nullptr || std::wstring(*pc->GetEOSId()) != queued.eos) { ++skipped; continue; }
            if (!UiPlayerIdentity::Matches(queued.playerDataId,UiCurrentPlayerDataId(pc))) { ++skipped; continue; }
            const auto& q = queued.request;
            auto reply = [&](const wchar_t* status, int price = -1) {
                const bool pushed = UiPushCachedNow(pc,queued.eos,QuoteUiProtocol::Reply(q.requestId, status, price));
                Log::GetLog()->info("[ZeroARKTrait] quoteui qid={} status={} pushed={}", AsaApi::Tools::Utf8Encode(q.requestId), AsaApi::Tools::Utf8Encode(status), pushed);
            };
            if (!queued.error.empty()) { reply(queued.error.c_str()); continue; }
            if (!g_ui_enabled) { reply(L"UI_DISABLED"); continue; }
            bool duplicate = false;
            APrimalDinoCharacter* dino = lookup.Get(q.id1, q.id2, duplicate, collect);
            if (duplicate) { reply(L"DUPLICATE_TARGET"); continue; }
            if (dino == nullptr) { reply(L"TARGET_NOT_FOUND"); continue; }
            if (!DinoOwnedByPlayer(pc, dino, true)) { reply(L"NOT_OWNED"); continue; }
            if (!UiTargetNear(pc,dino)) { reply(L"TOO_FAR"); continue; }
            const int price = ComputePrice(NormalizeTraitName(q.trait), q.tier - 1, DinoBlueprint(dino), queued.eos);
            if (price < 0) { reply(L"NO_PRICE"); continue; }
            const std::wstring token = IssueUiPurchaseTicket(pc, dino, queued.eos, q, price, queued.playerDataId);
            if (token.empty()) { reply(L"BUSY"); continue; }
            const bool pushed = UiPushCachedNow(pc,queued.eos,QuoteUiProtocol::Reply(q.requestId, L"OK", price) + L"|TOKEN=" + token);
            Log::GetLog()->debug("[ZeroARKTrait] quoteui qid={} status=OK pushed={}", AsaApi::Tools::Utf8Encode(q.requestId), pushed);
        }
        if (!batch.empty()) Log::GetLog()->debug("[ZeroARKTrait] quote_diag pump batch={} skipped={}", batch.size(), skipped);
    }

    // 玩家聊天回调：trait [1|2|3|4|单 <订单号>]
    void ChatQuery(AShooterPlayerController* pc, FString* cmd, int /*a*/, int /*b*/)
    {
        if (pc == nullptr || !g_cfg.chat_query) return;

        std::wstring body;
        if (cmd != nullptr)
        {
            body = StripAnyCmd(std::wstring(**cmd));
            body = Trim(body);
        }

        // v1.11.0：`trait 选 …` 是纯本地操作（只改内存里的"选定"，不碰引擎），**不受查询冷却限制** ——
        //   否则玩家刚发完 `trait 龙`，紧接着 `trait 选 1` 会被 5 秒冷却静默吃掉，看起来像"没反应"
        const bool is_select = (body.size() >= 1 && body[0] == L'选');
        if (!is_select)
        {
            const unsigned long long now = GetTickCount64();
            const std::map<const void*, unsigned long long>::iterator it = g_chat_last.find(pc);
            if (it != g_chat_last.end() && now - it->second < (unsigned long long)g_cfg.chat_cooldown_ms) return;
            g_chat_last[pc] = now;
        }

        // testentry：不需要引擎的命令（空/1/2/单/3/4/5/选）交给接收函数处理 —— 行为与文案一字不变
        {
            std::wstring reply, rawReply;
            if (ChatHandleBody(body, std::wstring(*AsaApi::GetApiUtils().GetSteamName(pc)), reply, true, &rawReply))
            {
                if (!reply.empty()) SayRich(pc, reply, rawReply.empty() ? nullptr : &rawReply);
                return;
            }
        }

        // v1.11.0 我附近的已驯服龙：`trait 龙`（带 zs/mod/数据 ⇒ 只发 #ZS| 结构化行给客户端 mod）
        if (body.size() >= 1 && body[0] == L'龙')
        {
            const std::wstring me_l = std::wstring(*AsaApi::GetApiUtils().GetSteamName(pc));
            if (me_l.empty()) { SayRich(pc, Msg(L"no_player_name")); return; }
            const bool structured = (body.find(L"zs") != std::wstring::npos)
                                    || (body.find(L"ZS") != std::wstring::npos)
                                    || (body.find(L"mod") != std::wstring::npos)
                                    || (body.find(L"数据") != std::wstring::npos);
            float rad = g_cfg.list_radius;
            const size_t sp = body.find(L' ');
            if (sp != std::wstring::npos)
            {
                const std::wstring raw_tok = body.substr(sp + 1);
                const float r2 = (float)_wtof(raw_tok.c_str());
                //  traitfix8j（1）：聊天入口 `trait 龙 <半径>` 原来只有下界（>= 500），没有上界 ——
                //   rad 最终被 (int)radius 打进 DinoListText 表头与 #ZS|DINOLIST 第 3 段，浮点转 int
                //   超界 = 未定义行为（实测 (int)1e12 = -727379968、(int)NaN = INT_MIN）。
                //   上界与 traitfix8i（3）同一口径：1e8 cm = 1000 公里。超界或非有限（nan/inf）
                //   ⇒ 这个参数当没写，回落 g_cfg.list_radius；界内值（500 <= r <= 1e8）行为一字不变。
                if (r2 >= 500.f && r2 <= 100000000.f) rad = r2;
                else if (!std::isfinite(r2) || r2 > 100000000.f)
                    Log::GetLog()->warn("[ZeroARKTrait] dino-list radius out of int range (chat entry `trait <dino> <radius>`, "
                                        "raw=[{}]) -> ignoring it and using config list_radius={}",
                                        AsaApi::Tools::Utf8Encode(raw_tok), g_cfg.list_radius);
            }
            SendDinoList(pc, me_l, rad, true, structured);
            return;
        }
        // v1.24.1 游戏内查价：`trait 查价 <词条> [级别1/2/3]`（别名 chajia / price）
        //   走与下单**完全相同**的算价路径（ComputePrice = 基础价×折扣 → 取整 → ×层级系数×物种系数）
        //   ⇒ 报出来的数就是真会扣的数 ✓
        //   为什么需要它：面板显示的价可能没命中"这只龙的物种系数"（带自定名的龙匹配不上物种表
        //   ⇒ 面板回落到 ×1），于是面板标 800、实际扣 1600 ⇒ 玩家以为被多扣 ✓ 这条命令给他准数。
        {
            std::vector<std::wstring> t0;
            Split(Trim(body), t0);
            if (!t0.empty() && (t0[0] == L"查价" || t0[0] == L"chajia" || t0[0] == L"price" || t0[0] == L"Price"))
            {
                if (t0.size() < 2) { SayRich(pc, Msg(L"price_usage")); return; }
                std::wstring tr;
                int tier = 0;
                //  traitfix8b（2）：方括号层级整串校验（玩家输入，[2oops] 不再被当 2 级）
                if (!ParseTraitToken(t0[1], tr, tier)) { SayRich(pc, Msg(L"buy_bad_tier")); return; }
                if (t0.size() >= 3)
                {
                    //  traitfix8b（2）：级别整串数字才认（2oops 不再被 _wtoi 当 2 级）
                    if (!AllDigits(t0[2])) { SayRich(pc, Msg(L"buy_bad_tier")); return; }
                    const int lv = _wtoi(t0[2].c_str());
                    if (lv >= 1 && lv <= 3) tier = lv - 1;
                }
                tr = NormalizeTraitName(tr);

                const std::wstring meQ = std::wstring(*AsaApi::GetApiUtils().GetSteamName(pc));
                FString eosF = pc->GetEOSId();
                const std::wstring eosQ = std::wstring(*eosF);

                std::wstring dinoQ, speciesQ, bpQ;
                DinoRef selQ;
                if (GetSelection(meQ, selQ) && selQ.id1 != 0)
                {
                    dinoQ = selQ.name;
                    speciesQ = selQ.species;
                    bpQ = selQ.blueprint;
                    if (bpQ.empty())
                    {
                        APrimalDinoCharacter* dsQ = FindDinoById(selQ.id1, selQ.id2);
                        if (dsQ != nullptr)
                        {
                            dinoQ = DinoNameOnly(dsQ);
                            bpQ = DinoBlueprint(dsQ);
                            speciesQ = DinoSpeciesDisplay(dsQ, bpQ);
                        }
                    }
                }
                if (bpQ.empty())
                {
                    APrimalDinoCharacter* dnQ = NearestDino(pc, g_cfg.near_radius);
                    if (dnQ != nullptr)
                    {
                        dinoQ = DinoNameOnly(dnQ);
                        bpQ = DinoBlueprint(dnQ);
                        speciesQ = DinoSpeciesDisplay(dnQ, bpQ);
                    }
                }
                if (bpQ.empty()) { SayRich(pc, Msg(L"pre_no_dino")); return; }
                const int priceQ = ComputePrice(tr, tier, bpQ, eosQ);
                if (priceQ == -2) { ([&](){ const std::wstring rawChatLog = Msg(L"trait_no_species", DisplayTraitName(tr)); SayRich(pc, Msg(L"trait_no_species", ChatSafeValue(DisplayTraitName(tr))), &rawChatLog); }()); return; }
                if (priceQ < 0) { ([&](){ const std::wstring rawChatLog =  Msg(L"trait_no_price", DisplayTraitName(tr)); SayRich(pc, Msg(L"trait_no_price", ChatSafeValue(DisplayTraitName(tr))), &rawChatLog); }()); return; }
                ([&](){ const std::wstring rawChatLog =  Msg(L"price_ok", DisplayTraitName(tr), std::to_wstring(tier + 1),
                            std::to_wstring(priceQ),
                            dinoQ + L" / " + (speciesQ.empty() ? bpQ : speciesQ)); SayRich(pc, Msg(L"price_ok", ChatSafeValue(DisplayTraitName(tr)), std::to_wstring(tier + 1),
                            std::to_wstring(priceQ),
                            ChatSafeValue(dinoQ) + L" / " + ChatSafeValue(speciesQ.empty() ? bpQ : speciesQ)), &rawChatLog); }());
                return;
            }
        }
        // v1.10.0 游戏内下单：`trait 买 <词条> [层级0/1/2]` → 入队，等机器人拉取处理（扣点+发货）
        // 修 bug：原来写 `body.compare(0, 3, L"买 ")` —— 拿 3 个 wchar 去比 2 个 wchar 的
        //   字面量（"买"+空格），长度不等 ⇒ 永远不相等 ⇒ 玩家发 trait 买 被当成没匹配、回了菜单。
        //   现在改成"首字符是 买 就算"（后面有没有空格都行）。
        if (body.size() >= 1 && body[0] == L'买')
        {
            if (!g_cfg.buy_request)
            {
                SayRich(pc, Msg(L"buy_disabled"));
                return;
            }
            std::vector<std::wstring> tt;
            Split(Trim(body.substr(1)), tt);
            if (tt.empty())
            {
                SayRich(pc, Msg(L"buy_usage"));
                return;
            }
            std::wstring tr;
            int tier = 0;
            //  traitfix8b（2）：方括号层级整串校验（Numb[2oops] 不再被静默当 2 级）
            if (!ParseTraitToken(tt[0], tr, tier)) { SayRich(pc, Msg(L"buy_bad_tier")); return; }
            //  对外"级别 1/2/3" ⇒ 内部 tier 0/1/2（`名字[层级]` 那种写法仍是内部 0/1/2，协议不动）
            if (tt.size() >= 2)
            {
                //  traitfix8b（2）：级别整串数字才认（3oops 不再被 _wtoi 当 3 级静默下单）
                if (!AllDigits(tt[1])) { SayRich(pc, Msg(L"buy_bad_tier")); return; }
                const int lv = _wtoi(tt[1].c_str());
                if (lv < 1 || lv > 3)
                {
                    SayRich(pc, Msg(L"buy_bad_tier"));
                    return;
                }
                tier = lv - 1;
            }
            tr = NormalizeTraitName(tr);
            const std::wstring me = std::wstring(*AsaApi::GetApiUtils().GetSteamName(pc));

            // v1.11.0：优先用玩家**选定**的那只龙（trait 龙 → trait 选 N）；没选才退回“身边最近那只”。
            // 同时取**物种名**（DinoNameTag）与 DinoID：机器人用物种名算真实身价、用 id 精确发货
            //（只给自设名字的话身价表匹配不到 ⇒ 会按默认系数少收钱）。
            std::wstring dino, species, bp;
            unsigned int sid1 = 0, sid2 = 0;
            bool use_sel = false;
            DinoRef sel;
            if (GetSelection(me, sel) && sel.id1 != 0)
            {
                dino = sel.name; species = sel.species; bp = sel.blueprint; sid1 = sel.id1; sid2 = sel.id2;
                if (bp.empty())
                {
                    APrimalDinoCharacter* ds = FindDinoById(sel.id1, sel.id2);
                    if (ds != nullptr)
                    {
                        dino = DinoNameOnly(ds);
                        bp = DinoBlueprint(ds);
                        species = DinoSpeciesDisplay(ds, bp);
                    }
                }
                use_sel = true;
            }
            if (!use_sel)
            {
                APrimalDinoCharacter* d_nearest = NearestDino(pc, g_cfg.near_radius);
                if (d_nearest != nullptr)
                {
                    dino = DinoNameOnly(d_nearest);
                    bp = DinoBlueprint(d_nearest);
                    species = DinoSpeciesDisplay(d_nearest, bp);
                    sid1 = d_nearest->DinoID1Field();
                    sid2 = d_nearest->DinoID2Field();
                }
            }
            std::wstring safeErr;
            const std::wstring err = EnqueueBuyReq(me, tr, tier, dino, bp, sid1, sid2, nullptr, &safeErr, pc);
            if (!err.empty()) { const std::wstring raw = Msg(L"buy_fail", err); SayRich(pc, Msg(L"buy_fail", safeErr.empty() ? ChatSafeValue(err) : safeErr), &raw); return; }
            ([&](){ const std::wstring rawChatLog =  Msg(L"buy_ok", DisplayTraitName(tr), std::to_wstring(tier + 1),
                        dino.empty() ? std::wstring(L"")
                                     : (use_sel ? (L"（按你选定的「" + dino + L" / " + species + L"」算价）")
                                                : (L"（按你身边最近的「" + dino + L" / " + species + L"」算价）"))); SayRich(pc, Msg(L"buy_ok", ChatSafeValue(DisplayTraitName(tr)), std::to_wstring(tier + 1),
                        dino.empty() ? std::wstring(L"")
                                     : (use_sel ? (L"（按你选定的「" + ChatSafeValue(dino) + L" / " + ChatSafeValue(species) + L"」算价）")
                                                : (L"（按你身边最近的「" + ChatSafeValue(dino) + L" / " + ChatSafeValue(species) + L"」算价）"))), &rawChatLog); }());
            return;
        }
        SayRich(pc, MenuText());
    }

    // ============ testentry：受控测试入口（自测场景运行器）============
    //   为什么要有它：假人路线已判死（没有现成 ASA 假人方案、SDK 无 AddOnPlayerJoined 类 API、
    //     -nullrhi 不能当主路径）⇒ 正解 = 把可独立验证的业务逻辑做成受控测试入口，让"没有真人
    //     玩家"也能自动测插件（依据 _research_fakeplayer.md 第 4/5 节）。真人只保留登录/离服、
    //     真实聊天 RPC、客户端面板这几条边界冒烟。
    //   入参 filter：可选场景前缀（如 S01 / 价 / 选）；空 = 跑全部。
    //   输出：结构化文本，每个场景一行 `[PASS]/[FAIL]`，末尾 `N PASS / M FAIL` 汇总；失败写明
    //     期望与实际。同一份文本同时落盘到 ZeroARKTrait-selftest-result.txt（便于对账）。
    //   安全约束（默认行为）：
    //     · 全程只调【纯逻辑 / 只读文件】函数 —— 绝不调引擎、不改任何生产配置文件、不动真实玩家点数；
    //     · 固定测试身份（SELFTEST-PLAYER / SELFTEST-EOS…），跑完把留下的内存状态清干净；
    //     · 唯一写盘：① 独立临时订单日志 _selftest_orders.tmp（跑完删除，绝不碰正式 orders.log）
    //                 ② 本报告文本。
    //   管理员闸门：本函数只在 EnqueueDispatch 的 `自测` 分支被调用 —— 该分支与其它管理命令同门，
    //     游戏内非管理员在 CmdDispatch 的 IsAdminCaller 处就被拒；RCON 通道本就是管理通道。
    void RunSelfTest(const std::wstring& filter, std::wstring& out)
    {
        int pass = 0, fail = 0, skip = 0;
        out = L"=== ZeroARKTrait 自测（受控测试入口）===\n";
        const std::wstring want = Trim(filter);
        auto wantRun = [&](const std::wstring& id) -> bool {
            if (want.empty()) return true;
            return _wcsnicmp(id.c_str(), want.c_str(), want.size()) == 0
                || id.find(want) != std::wstring::npos;
        };
        auto ok1 = [&](const std::wstring& id, const std::wstring& desc, bool cond) {
            if (cond) { ++pass; out += L"[PASS] " + id + L" " + desc + L"\n"; }
            else      { ++fail; out += L"[FAIL] " + id + L" " + desc + L"\n"; }
        };
        auto okS = [&](const std::wstring& id, const std::wstring& desc,
                       const std::wstring& got, const std::wstring& exp) {
            if (got == exp) { ++pass; out += L"[PASS] " + id + L" " + desc + L"\n"; }
            else { ++fail; out += L"[FAIL] " + id + L" " + desc +
                   L" | 期望=" + exp + L" 实际=" + got + L"\n"; }
        };
        auto okI = [&](const std::wstring& id, const std::wstring& desc,
                       long long got, long long exp) {
            if (got == exp) { ++pass; out += L"[PASS] " + id + L" " + desc + L"\n"; }
            else { ++fail; out += L"[FAIL] " + id + L" " + desc +
                   L" | 期望=" + std::to_wstring(exp) + L" 实际=" + std::to_wstring(got) + L"\n"; }
        };
        auto noteSkip = [&](const std::wstring& id, const std::wstring& desc) {
            ++skip; out += L"[SKIP] " + id + L" " + desc + L"\n";
        };

        // ---- S01 命令解析：DinoID 整串十进制 + UINT 范围 ----
        if (wantRun(L"S01")) {
            unsigned int v = 0;
            ok1(L"S01.1", L"ParseDinoIdU32(\"0\") 接受 =0", ParseDinoIdU32(L"0", v) && v == 0u);
            ok1(L"S01.2", L"ParseDinoIdU32(\"4294967295\") 接受 =UINT_MAX", ParseDinoIdU32(L"4294967295", v) && v == 4294967295u);
            ok1(L"S01.3", L"ParseDinoIdU32(\"4294967296\") 拒绝(溢出)", !ParseDinoIdU32(L"4294967296", v));
            ok1(L"S01.4", L"ParseDinoIdU32(\"abc\") 拒绝(非数字)", !ParseDinoIdU32(L"abc", v));
            ok1(L"S01.5", L"ParseDinoIdU32(\"\") 拒绝(空)", !ParseDinoIdU32(L"", v));
            ok1(L"S01.6", L"ParseDinoIdU32(\"12a\") 拒绝(夹字母)", !ParseDinoIdU32(L"12a", v));
            ok1(L"S01.7", L"ParseDinoIdU32(\"007\") 接受 =7", ParseDinoIdU32(L"007", v) && v == 7u);
        }
        // ---- S02 命令解析：方括号层级整串校验 ----
        if (wantRun(L"S02")) {
            std::wstring nm; int tier = -1;
            ok1(L"S02.1", L"ParseTraitToken(\"Numb\") 无层级 tier=0", ParseTraitToken(L"Numb", nm, tier) && nm == L"Numb" && tier == 0);
            ok1(L"S02.2", L"ParseTraitToken(\"Numb[2]\") tier=2", ParseTraitToken(L"Numb[2]", nm, tier) && nm == L"Numb" && tier == 2);
            ok1(L"S02.3", L"ParseTraitToken(\"Numb[2oops]\") 拒绝(非整串数字)", !ParseTraitToken(L"Numb[2oops]", nm, tier));
            ok1(L"S02.4", L"ParseTraitToken(\"Numb[abc]\") 拒绝", !ParseTraitToken(L"Numb[abc]", nm, tier));
            ok1(L"S02.5", L"ParseTraitToken(\"Numb[0]\") tier=0", ParseTraitToken(L"Numb[0]", nm, tier) && tier == 0);
        }
        // ---- S03 词条名归一化 / 显示名 ----
        if (wantRun(L"S03")) {
            okS(L"S03.1", L"NormalizeTraitName(\"嗜血\") = Vampiric", NormalizeTraitName(L"嗜血"), L"Vampiric");
            okS(L"S03.2", L"NormalizeTraitName(未知名) 原样返回", NormalizeTraitName(L"__no_such__"), L"__no_such__");
            okS(L"S03.3", L"DisplayTraitName(\"Vampiric\") = 嗜血(Vampiric)", DisplayTraitName(L"Vampiric"), L"嗜血(Vampiric)");
        }
        // ---- S04 数值/布尔严格解析（含边界与畸形） ----
        if (wantRun(L"S04")) {
            ok1(L"S04.1", L"AllDigits(\"\") 拒绝", !AllDigits(L""));
            ok1(L"S04.2", L"AllDigits(\"123\") 接受", AllDigits(L"123"));
            ok1(L"S04.3", L"AllDigits(\"-1\") 拒绝", !AllDigits(L"-1"));
            int iv = 0;
            ok1(L"S04.4", L"StrictInt(\"5\") = 5", StrictInt(L"5", iv) && iv == 5);
            ok1(L"S04.5", L"StrictInt(\"abc\") 拒绝", !StrictInt(L"abc", iv));
            ok1(L"S04.6", L"StrictInt(\"2147483648\") 拒绝(超 int)", !StrictInt(L"2147483648", iv));
            ok1(L"S04.7", L"StrictInt(\" 7 \") = 7（去首尾空白）", StrictInt(L" 7 ", iv) && iv == 7);
            double dv = 0.0;
            ok1(L"S04.8", L"StrictFloat(\"0.5\") = 0.5", StrictFloat(L"0.5", dv) && dv > 0.49 && dv < 0.51);
            ok1(L"S04.9", L"StrictFloat(\"1abc\") 拒绝(数字前缀+垃圾)", !StrictFloat(L"1abc", dv));
            bool bv = false;
            ok1(L"S04.10", L"ParseBoolStrict(\"1\") = true", ParseBoolStrict(L"1", bv) && bv);
            ok1(L"S04.11", L"ParseBoolStrict(\"off\") = false", ParseBoolStrict(L"off", bv) && !bv);
            ok1(L"S04.12", L"ParseBoolStrict(\"maybe\") 拒绝", !ParseBoolStrict(L"maybe", bv));
        }
        // ---- S05 命令解析：目标 token（玩家名 / id: / name:） ----
        if (wantRun(L"S05")) {
            Job tj;
            ok1(L"S05.1", L"ParseTargetToken(\"id:5:6\") by_id 5:6", ParseTargetToken(L"id:5:6", tj) && tj.by_id && tj.id1 == 5 && tj.id2 == 6);
            ok1(L"S05.2", L"ParseTargetToken(\"id:abc\") 拒绝", !ParseTargetToken(L"id:abc", tj));
            ok1(L"S05.3", L"ParseTargetToken(\"name:Foo\") by_name=Foo", ParseTargetToken(L"name:Foo", tj) && tj.by_name && tj.name_sub == L"Foo");
            ok1(L"S05.4", L"ParseTargetToken(\"PlayerOne\") 玩家名", ParseTargetToken(L"PlayerOne", tj) && tj.player == L"PlayerOne");
            ok1(L"S05.5", L"ParseTargetToken(\"id:4294967296\") 拒绝(溢出)", !ParseTargetToken(L"id:4294967296", tj));
        }
        // ---- S06 权限与折扣规则 ----
        if (wantRun(L"S06")) {
            ok1(L"S06.1", L"DiscountFor({}) = 0", DiscountFor(std::vector<std::wstring>()) == 0.0f);
            std::vector<std::wstring> nog; nog.push_back(L"__no_such_group__");
            ok1(L"S06.2", L"DiscountFor(未知组) = 0", DiscountFor(nog) == 0.0f);
            ok1(L"S06.3", L"PermHas(空 eos) = false", !PermHas(L"", L"x"));
            ok1(L"S06.4", L"PermHas(空 perm) = false", !PermHas(L"eos", L""));
            ok1(L"S06.5", L"PermGroups(空) = 空", PermGroups(L"").empty());
            ok1(L"S06.6", L"PermGroupsCached(空) = 空", PermGroupsCached(L"").empty());
            if (!g_shop_discount_table.empty()) {
                std::vector<std::wstring> g1; g1.push_back(g_shop_discount_table[0].first);
                float expD = g_shop_discount_table[0].second;
                if (expD < 0.0f) expD = 0.0f; if (expD > 95.0f) expD = 95.0f;
                okI(L"S06.7", L"DiscountFor(折扣表首组) 与表值一致（钳 0..95）",
                    (long long)DiscountFor(g1), (long long)expD);
            } else {
                noteSkip(L"S06.7", L"折扣表为空（未加载 discounts.ini），跳过折扣值一致性");
            }
        }
        // ---- S07 价格与业务规则（越界 / 未列物种 / 折扣） ----
        if (wantRun(L"S07")) {
            if (g_shop_price_table.empty()) {
                noteSkip(L"S07", L"价目表为空（未加载价目表.ini），跳过价格规则");
            } else {
                const std::wstring tr = g_shop_price_table[0].first;
                const std::vector<std::wstring> none;
                okI(L"S07.0", L"空物种/蓝图 => -2（拒买）", (long long)ComputePriceWith(tr, 0, L"", none), -2);
                okI(L"S07.4", L"未定价词条 => -1", (long long)ComputePriceWith(L"__no_such_trait_zzz__", 0, L"", none), -1);
                const int pBad = ComputePriceWith(tr, 0, L"__no_such_species_zzz__", none);
                if (g_species_use_default && g_shop_species_default >= 0.0)
                    ok1(L"S07.5", L"未列物种(use_species_default=1 且有 default) => 正价", pBad > 0);
                else
                    okI(L"S07.6", L"未列物种(无兜底) => -2", (long long)pBad, -2);
                if (g_shop_species_table.empty()) {
                    noteSkip(L"S07.1", L"物种蓝图表为空，跳过已列蓝图定价断言");
                } else {
                    const std::wstring bp0 = g_shop_species_table[0].first;
                    const int p0 = ComputePriceWith(tr, 0, bp0, none);
                    ok1(L"S07.1", L"已定价词条 + 表内蓝图 => 正价", p0 > 0);
                    okI(L"S07.2", L"tier=-1 与 tier=0 同价（下越界钳位）", (long long)ComputePriceWith(tr, -1, bp0, none), (long long)p0);
                    okI(L"S07.3", L"tier=3 与 tier=2 同价（上越界钳位）",
                        (long long)ComputePriceWith(tr, 3, bp0, none), (long long)ComputePriceWith(tr, 2, bp0, none));
                    if (!g_shop_discount_table.empty()) {
                        std::vector<std::wstring> g1; g1.push_back(g_shop_discount_table[0].first);
                        ok1(L"S07.7", L"折扣价 <= 无折扣价", ComputePriceWith(tr, 0, bp0, g1) <= p0);
                    }
                }
            }
        }
        // ---- S08 持久化与恢复：订单日志（WAL）状态机 + 损坏行 ----
        if (wantRun(L"S08")) {
            const std::wstring tmp = AsaApi::Tools::Utf8Decode(
                AsaApi::Tools::GetCurrentDir() + "/ArkApi/Plugins/ZeroARKTrait/_selftest_orders.tmp");
            {
                std::ofstream f(AsaApi::Tools::Utf8Encode(tmp).c_str(), std::ios::binary | std::ios::trunc);
                if (f.is_open()) {
                    f << "ORDER|PENDING|PLUGIN-1-10|EOS|P|Numb|0|100|1|2|note|stamp\n";
                    f << "ORDER|DELIVERING|PLUGIN-1-11|EOS|P|Numb|0|100|1|2|note|stamp\n";
                    f << "ORDER|REFUNDING|PLUGIN-1-12|EOS|P|Numb|0|100|1|2|note|stamp\n";
                    // traitfix-chargesym（P0-1）：扣费"提交结果不明"态 —— 必须与 DELIVERING/REFUNDING
                    //   同桶（能找到、不自动重做）。序号用 16（不碰 20 这个续号锚点，S08.9 期望不变）
                    f << "ORDER|CHARGE_UNCLEAR|PLUGIN-1-16|EOS|P|Numb|0|100|1|2|note|stamp\n";
                    f << "ORDER|DELIVERED|PLUGIN-1-13|EOS|P|Numb|0|100|1|2|note|stamp\n";
                    f << "ORDER|REFUNDED|PLUGIN-1-14|EOS|P|Numb|0|100|1|2|note|stamp\n";
                    f << "ORDER|PENDING|PLUGIN-1-20|EOS|P|Numb|0|100|1|2|note|stamp\n";   // 同单后续状态覆盖
                    f << "ORDER|DELIVERED|PLUGIN-1-20|EOS|P|Numb|0|100|1|2|note|stamp\n"; // 最后一行=DELIVERED
                    f << "ORDER|WEIRD|PLUGIN-1-15|EOS|P|Numb|0|100|1|2|note|stamp\n";     // 未知状态行
                    f << "ORDER|PENDING|NOTPLUGIN-x|EOS|P|Numb|0|100|1|2|note|stamp\n";   // 订单号形态损坏
                    f << "ORDER|PENDING|PLUGIN-1\n";                                       // 字段数不足
                }
            }
            //  收口（2026-10-07）：本函数内部原本会往正式 trait_audit.log 追加 2~3 行
            //   （未知状态行/订单号损坏行 ⇒ OrdersScanPending 内部 AuditLog）——现在把审计出口
            //   指向局部串，随结果文件落盘，**绝不写正式审计**。
            std::wstring auditTest;
            const OrdersScanResult sc = OrdersScanPending(tmp, &auditTest);
            ok1(L"S08.1", L"独立临时订单日志存在且可读", sc.exists && sc.readable);
            okI(L"S08.2", L"PENDING 桶 = 1", (long long)sc.pending.size(), 1);
            ok1(L"S08.3", L"PENDING 桶成员 = PLUGIN-1-10", !sc.pending.empty() && sc.pending[0].oid == L"PLUGIN-1-10");
            ok1(L"S08.4", L"同单取最后一行已知状态（PLUGIN-1-20 已 DELIVERED → 不在 PENDING）",
                sc.pending.size() == 1 && sc.pending[0].oid != L"PLUGIN-1-20");
            okI(L"S08.5", L"uncertain 桶 = 3（DELIVERING + REFUNDING + CHARGE_UNCLEAR）", (long long)sc.uncertain.size(), 3);
            {
                //  traitfix-chargesym（P0-1）：扣费"提交结果不明"必须【被恢复扫描找到】且落在
                //   uncertain 桶（=不自动重做、进人工清单），既不在 pending 也不在 manual。
                bool inUncertain = false, inPending = false;
                for (size_t i = 0; i < sc.uncertain.size(); ++i)
                    if (sc.uncertain[i].oid == L"PLUGIN-1-16") inUncertain = true;
                for (size_t i = 0; i < sc.pending.size(); ++i)
                    if (sc.pending[i].oid == L"PLUGIN-1-16") inPending = true;
                ok1(L"S08.13", L"CHARGE_UNCLEAR 单进 uncertain（找到、不自动重做）", inUncertain);
                ok1(L"S08.14", L"CHARGE_UNCLEAR 单不进 pending（不许自动补发/退费）", !inPending);
                ok1(L"S08.15", L"OrdersStateKnown(CHARGE_UNCLEAR) = true（不是未知行）",
                    OrdersStateKnown(L"CHARGE_UNCLEAR"));
            }
            ok1(L"S08.6", L"未知状态行进入 manual 桶（保守按挂起）", !sc.manual.empty());
            ok1(L"S08.7", L"订单号形态损坏进入 corruptOnly", sc.corruptOnly.count(L"NOTPLUGIN-x") != 0);
            ok1(L"S08.8", L"未知/损坏行被计数（>=3）", sc.unknownLines >= 3);
            okI(L"S08.9", L"续号锚点 maxSeq = 20", (long long)sc.maxSeq, 20);
            unsigned long long sq = 0;
            ok1(L"S08.10", L"OrdersSeqOfOid(PLUGIN-1-15) = 15", OrdersSeqOfOid(L"PLUGIN-1-15", &sq) && sq == 15);
            ok1(L"S08.11", L"OrdersSeqOfOid(NOTPLUGIN-x) 拒绝", !OrdersSeqOfOid(L"NOTPLUGIN-x", &sq));
            ok1(L"S08.12", L"OrdersSeqOfOid(PLUGIN-1) 拒绝(缺序号段)", !OrdersSeqOfOid(L"PLUGIN-1", &sq));
            std::remove(AsaApi::Tools::Utf8Encode(tmp).c_str());   // 跑完删除独立临时文件
            if (!auditTest.empty()) out += auditTest;   // 原本要写正式审计的行，改落本结果文件
        }
        // ---- S09 进服/离服接收函数：会话状态机（新会话 / 重连 / 到点提醒 / 下线清理） ----
        //   收口（2026-10-07）：**在独立副本上跑** —— JoinSessionOnSeen/JoinSessionSweep 传入
        //   局部表 ⇒ 不再改动任何真实全局状态（原来传空 seen 会清空全体在线玩家的会话状态、
        //   让下个 Tick 全体重排进服提醒 + 强制推 x5），也消除了与 Tick 线程的数据竞争。
        if (wantRun(L"S09")) {
            const std::wstring te = L"SELFTEST-EOS-0000000000000000000000";
            std::map<std::wstring, int> locState;
            std::map<std::wstring, unsigned long long> locTipDue;
            ShopSession::Owners locTipPc;
            std::map<std::wstring, int> locForce;
            std::map<std::wstring, std::wstring> locLastPushed;
            const ShopSession::Owner tok1{{5,1},{8,1},11};
            const ShopSession::Owner tok2{{5,2},{8,1},11};
            const JoinSessionAct a1 = JoinSessionOnSeen(te, tok1, 100000ULL,
                                                        &locState, &locTipDue, &locTipPc, &locForce);
            ok1(L"S09.1", L"首次见到 = 新会话", a1.newSession);
            if (g_shop_join_tip) ok1(L"S09.2", L"新会话排进服提醒", a1.queueJoinTip);
            const JoinSessionAct a2 = JoinSessionOnSeen(te, tok1, 100001ULL,
                                                        &locState, &locTipDue, &locTipPc, &locForce);
            ok1(L"S09.3", L"同一会话令牌 = 不重复算新会话/重连", !a2.newSession && !a2.reconnect);
                const JoinSessionAct a3 = JoinSessionOnSeen(te, tok2, 100002ULL,
                                                            &locState, &locTipDue, &locTipPc, &locForce);
                ok1(L"S09.4", L"会话令牌变化 = 重连", a3.reconnect);
            if (g_shop_join_tip) {
                ok1(L"S09.5", L"重连排进服提醒", a3.queueJoinTip);
                unsigned long long due = 0;
                { std::map<std::wstring, unsigned long long>::iterator itd = locTipDue.find(te);
                  if (itd != locTipDue.end()) due = itd->second; }
                if (due > 0) {
                    const JoinSessionAct a4 = JoinSessionOnSeen(te, tok2, due,
                                                                &locState, &locTipDue, &locTipPc, &locForce);
                    ok1(L"S09.6", L"到点 = 该发进服提醒", a4.sendJoinTip);
                } else noteSkip(L"S09.6", L"进服提醒未排队，跳过到点判定");
            }
            // 下线清理（全部在独立副本上）：空 seen ⇒ 测试玩家被清出
            std::map<std::wstring, int> emptySeen;
            JoinSessionSweep(emptySeen, &locState, &locLastPushed, &locTipDue, &locTipPc);
            ok1(L"S09.7", L"下线清理后会话状态已移除（独立副本）", locState.find(te) == locState.end());
            // 再验证"在 seen 里的键保留、不在的仍被清"（独立副本，双向）
            locState[L"SELFTEST-EOS-KEEP"] = 2;
            locState[te] = 2;
            std::map<std::wstring, int> keepSeen; keepSeen[L"SELFTEST-EOS-KEEP"] = 1;
            JoinSessionSweep(keepSeen, &locState, &locLastPushed, &locTipDue, &locTipPc);
            ok1(L"S09.8", L"在 seen 里的会话被保留、不在的仍被清（独立副本）",
                locState.count(L"SELFTEST-EOS-KEEP") != 0 && locState.count(te) == 0);
        }
        // ---- S10 聊天接收函数：解析 / 校验 / 只读回执 / 错误路径 ----
        if (wantRun(L"S10")) {
            const std::wstring tp = L"SELFTEST-PLAYER";
            std::wstring r;
            ok1(L"S10.1", L"空命令 => 菜单（已消费）", ChatHandleBody(L"", tp, r) && r == MenuText());
            ok1(L"S10.2", L"\"3\" => 词条中文名总表", ChatHandleBody(L"3", tp, r) && r == TraitNameListText());
            ok1(L"S10.3", L"\"2\" => 订单查询提示", ChatHandleBody(L"2", tp, r) && r == Msg(L"order_query_tip"));
            ok1(L"S10.4", L"\"选 1\"（无列表）=> sel_bad_index 错误回执",
                ChatHandleBody(L"选 1", tp, r) && r == Msg(L"sel_bad_index"));
            ok1(L"S10.5", L"\"选 id:abc\" => id 格式错误回执",
                ChatHandleBody(L"选 id:abc", tp, r) && r.compare(0, 12, L"ERR: id 参数必须") == 0);
            ok1(L"S10.6", L"\"龙 500\" => 交回引擎分支(false)", !ChatHandleBody(L"龙 500", tp, r));
            ok1(L"S10.7", L"\"买 Foo\" => 交回引擎分支(false)", !ChatHandleBody(L"买 Foo", tp, r));
            ok1(L"S10.8", L"\"查价 Foo\" => 交回引擎分支(false)", !ChatHandleBody(L"查价 Foo", tp, r));
            ok1(L"S10.9", L"\"单 ZZZ\" => 只读审计回执（已消费、非空）",
                ChatHandleBody(L"单 ZZZ", tp, r) && !r.empty());
            {
                const bool handled = ChatHandleBody(L"选 id:5:6", tp, r);
                bool stored = false;
                { std::lock_guard<std::mutex> lock(g_mu);
                  std::map<std::wstring, DinoRef>::iterator it = g_sel.find(tp);
                  if (it != g_sel.end()) stored = (it->second.id1 == 5u && it->second.id2 == 6u); }
                ok1(L"S10.10", L"\"选 id:5:6\" 存入选中(5:6)", handled && stored);
            }
            { std::lock_guard<std::mutex> lock(g_mu); g_sel.erase(tp); g_last_list.erase(tp); }   // 清测试残留
            ok1(L"S10.11", L"\"帮助\" => 菜单（已消费）", ChatHandleBody(L"帮助", tp, r) && r == MenuText());
        }
        // ---- S11 错误路径回执（只读查询） ----
        if (wantRun(L"S11")) {
            okS(L"S11.1", L"QueryAuditByOrder(\"\") = 订单号为空", QueryAuditByOrder(L""), L"订单号为空");
            ok1(L"S11.2", L"QueryAuditByOrder(不存在单号) 有明确回执", !QueryAuditByOrder(L"__no_such_order__").empty());
        }
        // ---- S12 订单队列：入队上限边界（用 EnqueueJob 的上限覆盖参数，不改全局配置） ----
        //   收口（2026-10-07）：原来临时改 g_cfg.queue_max（其它线程读它不加锁 ⇒ 数据竞争）；
        //   现在传覆盖值 0，直接验证"上限边界"，**g_cfg.queue_max 全程不动**。
        if (wantRun(L"S12")) {
            Job jj; jj.kind = 3; jj.player = L"__selftest__";
            std::wstring qerr;
            const bool rejected = !EnqueueJob(jj, &qerr, 0);   // 上限 0 ⇒ 入队必被拒（不会真的加进队列）
            ok1(L"S12.1", L"队列上限=0 时入队被拒且带回拒绝文案", rejected && !qerr.empty());
        }

        out += L"---- 汇总: " + std::to_wstring(pass) + L" PASS / " + std::to_wstring(fail) + L" FAIL ----\n";
        if (skip > 0)
            out += L"（另有 " + std::to_wstring(skip) + L" 项因未加载相关配置而跳过）\n";

        // 同一份文本落盘（便于对账；独立文件，非生产配置）
        const std::wstring path = AsaApi::Tools::Utf8Decode(
            AsaApi::Tools::GetCurrentDir() + "/ArkApi/Plugins/ZeroARKTrait/ZeroARKTrait-selftest-result.txt");
        std::ofstream rf(AsaApi::Tools::Utf8Encode(path).c_str(), std::ios::binary | std::ios::trunc);
        if (rf.is_open()) { rf << AsaApi::Tools::Utf8Encode(out); rf.flush(); rf.close(); }
    }

    // 查单可以直接在回调里做完（只读文件、不碰引擎 ⇒ 任何线程都安全），
    // 这样 RCON 回执里就能带回审计内容，机器人不用去读文件。
    bool TryHandleQuery(const std::wstring& body, std::wstring& out)
    {
        std::vector<std::wstring> t;
        Split(Trim(body), t);
        if (t.empty()) return false;
        const std::wstring& a = t[0];
        if (a == L"菜单" || a == L"caidan" || a == L"menu" || a == L"Menu") { out = MenuText(); return true; }
        if (a == L"词条名" || a == L"名单" || a == L"names") { out = TraitNameListText(); return true; }
        if (!(a == L"查单" || a == L"chadan" || a == L"query" || a == L"Query")) return false;
        out = QueryAuditByOrder(t.size() >= 2 ? t[1] : L"");
        return true;
    }

    // --------------------------------------------------------- console callbacks
    // 权限闸门：本插件**不向玩家开放**（删词条尤其不开放）。
    //   pc == nullptr  => RCON 或服务端控制台（管理侧）⇒ 放行
    //   pc != nullptr  => 有玩家在敲：只有拿到 CheatManager（= 管理员/已开作弊）才放行
    bool IsAdminCaller(APlayerController* pc)
    {
        if (pc == nullptr) return true;
        if (pc->CheatManagerField() != nullptr) return true;
        // 官方 Permissions 插件接入：开关开着时，再问一次服主配置的管理权限
        const std::wstring eos(*pc->GetEOSId());
        if (g_perm_has_perm_enabled && PermHas(eos, g_shop_perm_admin))
        {
            Log::GetLog()->info("[ZeroARKTrait] console command allowed via Permissions (pc={}, eos prefix={})",
                                static_cast<const void*>(pc), AsaApi::Tools::Utf8Encode(eos.substr(0, 8)));
            return true;
        }
        Log::GetLog()->warn("[ZeroARKTrait] refused a non-admin console command (pc={}, eos prefix={})",
                            static_cast<const void*>(pc), AsaApi::Tools::Utf8Encode(eos.substr(0, 8)));
        return false;
    }

    void CmdDispatch(APlayerController* pc, FString* cmd, bool /*log*/)
    {
        if (cmd == nullptr || !IsAdminCaller(pc)) return;
        const std::wstring body = StripAnyCmd(std::wstring(**cmd));
        //  traitfix8b（8）：调用方标识 —— 游戏内管理员用 EOS；服务端控制台（pc==nullptr）拿不到
        //   发起人 ⇒ 传空串 = 旧行为（信箱里全部行都能取）
        std::wstring caller;
        if (pc != nullptr) caller = std::wstring(*pc->GetEOSId());
        std::wstring r;
        if (TryHandleQuery(body, r)) { Say(nullptr, r); return; }   // 菜单/名单/查单：直接回
        EnqueueDispatch(body, r, caller);
        Say(nullptr, r);
    }
    void CmdAdd(APlayerController* pc, FString* cmd, bool /*log*/)
    {
        if (cmd == nullptr || !IsAdminCaller(pc)) return;
        std::wstring r;
        Enqueue(1, StripAnyCmd(std::wstring(**cmd)), r);
    }
    void CmdDel(APlayerController* pc, FString* cmd, bool /*log*/)
    {
        if (cmd == nullptr || !IsAdminCaller(pc)) return;
        std::wstring r;
        Enqueue(2, StripAnyCmd(std::wstring(**cmd)), r);
    }
    void CmdList(APlayerController* pc, FString* cmd, bool /*log*/)
    {
        if (cmd == nullptr || !IsAdminCaller(pc)) return;
        std::wstring r;
        Enqueue(3, StripAnyCmd(std::wstring(**cmd)), r);
    }
    void CmdHelp(APlayerController* pc, FString* /*cmd*/, bool /*log*/)
    {
        if (!IsAdminCaller(pc)) return;
        Say(nullptr, HelpText());
    }

    // ------------------------------------------------------------ RCON callbacks
    //  ===== trait25fix F2：RCON 回复里的中文变 ? =====
    //  丢码的那一跳不在插件里：插件交出的是完好的 UTF-16（同一个字符串写日志/写文件都是好的），
    //  是引擎原生 SendMessage 把 FString 变成单字节上线时按**当前 ANSI 码页**收窄的
    //  （SDK 只提供 SendMessageW(int,int,FString&)，没有发原始字节的口子；
    //   RCONClientConnection.DataBuffer 是 TArray<signed char>，收窄结果落在那里）。
    //  wine 服的 ACP=1252 装不下汉字 ⇒ 用默认字符 '?'(0x3F) 顶上 —— 真机 hex 里的 3f3f3f3f 就是这么来的。
    //  所以给出四种交法，用 rcon_wire 选（不同服的码页是真的不一样：中文 Windows=936、wine=1252、
    //  开了系统 UTF-8 的 Windows=65001），auto 按本机实测挑，`Trait 编码` 现场对照给运维看。
    //  交法取值见文件头部的 RconWireMode（plain / bytes / full）。

    // 按当前 ANSI 码页把宽串收窄成字节（拿它判断"哪种交法上线后正好是那串 UTF-8 字节"）
    bool AcpNarrow(const std::wstring& w, std::string& out)
    {
        out.clear();
        if (w.empty()) return true;
        const int n = WideCharToMultiByte(CP_ACP, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
        if (n <= 0) return false;
        out.resize((size_t)n);
        return WideCharToMultiByte(CP_ACP, 0, w.c_str(), (int)w.size(), &out[0], n, nullptr, nullptr) == n;
    }

    // 每个 UTF-8 字节 → 一个宽字符（0x00..0xFF）
    std::wstring Utf8BytesAsWide(const std::string& u8)
    {
        std::wstring w;
        w.reserve(u8.size());
        for (size_t i = 0; i < u8.size(); ++i) w += (wchar_t)(unsigned char)u8[i];
        return w;
    }

    //  UTF-8 字节 → 宽字符（高字节走 0xFF00+byte）
    std::wstring Utf8FullwidthAsWide(const std::string& u8)
    {
        std::wstring w;
        w.reserve(u8.size());
        for (size_t i = 0; i < u8.size(); ++i)
            w += ((unsigned char)u8[i] & 0x80) ? (wchar_t)(0xFF00 + (unsigned char)u8[i])
                                               : (wchar_t)(unsigned char)u8[i];
        return w;
    }

    // 把 text 变成"上线后应该是那串 UTF-8 字节"的形式
    std::wstring RconWirePack(const std::wstring& text, int mode)
    {
        if (mode == RCON_WIRE_UTF8_BYTES) return Utf8BytesAsWide(AsaApi::Tools::Utf8Encode(text));
        if (mode == RCON_WIRE_FULLWIDTH)  return Utf8FullwidthAsWide(AsaApi::Tools::Utf8Encode(text));
        return text;
    }

    // 探测：哪种交法在**这台机器的码页**上能还原出 UTF-8 —— 起服时定一次，结果进日志便于换服排查
    void RconWireDetect()
    {
        if (g_rcon_wire_cfg >= 0)
        {
            g_rcon_wire_mode = g_rcon_wire_cfg;
            Log::GetLog()->info("[ZeroARKTrait] rcon wire: ACP={} 按 rcon_wire 指定 mode={}", (int)GetACP(), g_rcon_wire_mode);
            return;
        }
        const std::wstring probe = L"零一二三四五六七八九十 Trait 中文回执";
        const std::string  want  = AsaApi::Tools::Utf8Encode(probe);   // 期望出现在线上的字节
        std::string got;
        const int cands[] = { RCON_WIRE_PLAIN, RCON_WIRE_UTF8_BYTES, RCON_WIRE_FULLWIDTH };
        for (size_t i = 0; i < 3; ++i)
        {
            if (AcpNarrow(RconWirePack(probe, cands[i]), got) && got == want)
            {
                g_rcon_wire_mode = cands[i];
                Log::GetLog()->info("[ZeroARKTrait] rcon wire: ACP={} auto 选中 mode={}（能还原 UTF-8）",
                                    (int)GetACP(), cands[i]);
                return;
            }
        }
        g_rcon_wire_mode = RCON_WIRE_PLAIN;
        Log::GetLog()->warn("[ZeroARKTrait] rcon wire: ACP={} 三种交法在本机码页上都还原不出 UTF-8（最后一条收窄结果 [{}]）；"
                            "回执按原样发（中文可能仍显示成 ?）。逐条对照请看 `Trait 编码`，可用 rcon_wire 手工指定。",
                            (int)GetACP(), got);
    }

    // 交给 SendMessageW 之前的最后一道加工
    std::wstring RconWireText(const std::wstring& text)
    {
        return RconWirePack(text, g_rcon_wire_mode);
    }

    // `Trait 编码`：现场对照 —— 一次回复里同时发三种写法（这一条走 RconReplyRaw，不再叠加当前 mode），
    //   运维端按 UTF-8 解字节，哪一行是干净中文就把 rcon_wire 定成那种。
    //   附带把这条命令收到的原始宽字符码点报出来（看清入站那一跳做了什么）。
    std::wstring RconWireSelfTest(const std::wstring& rawBody)
    {
        const std::wstring sample = L"中文回执 ZeroARK 词条 100";
        std::wstring units;
        for (size_t i = 0; i < rawBody.size() && i < 24; ++i)
        {
            wchar_t buf[8];
            swprintf_s(buf, L"%04X ", (unsigned)rawBody[i]);
            units += buf;
        }
        const std::string u8 = AsaApi::Tools::Utf8Encode(sample);
        std::wstring out = L"ENC acp=" + std::to_wstring((int)GetACP())
                         + L" mode=" + std::to_wstring(g_rcon_wire_mode) + L"\n";
        out += L"A plain  : " + sample + L"\n";
        out += L"B bytes  : " + Utf8BytesAsWide(u8) + L"\n";
        out += L"C full   : " + Utf8FullwidthAsWide(u8) + L"\n";
        out += L"D inbound-units: " + (units.empty() ? std::wstring(L"(no cjk arg in this command)") : units) + L"\n";
        return out;
    }

    void RconReply(RCONClientConnection* conn, RCONPacket* packet, const std::wstring& text)
    {
        FString out = RconWireText(text).c_str();
        conn->SendMessageW(packet->Id, 0, &out);
    }

    //  已经是线上形态的回执（`Trait 编码` 用）：不再按当前 mode 加工
    void RconReplyRaw(RCONClientConnection* conn, RCONPacket* packet, const std::wstring& wireText)
    {
        FString out = wireText.c_str();
        conn->SendMessageW(packet->Id, 0, &out);
    }
    void RconAdd(RCONClientConnection* conn, RCONPacket* packet, UWorld* /*w*/)
    {
        std::wstring r;
        Enqueue(1, StripAnyCmd(std::wstring(*packet->Body)), r);
        RconReply(conn, packet, r);
    }
    void RconDel(RCONClientConnection* conn, RCONPacket* packet, UWorld* /*w*/)
    {
        std::wstring r;
        Enqueue(2, StripAnyCmd(std::wstring(*packet->Body)), r);
        RconReply(conn, packet, r);
    }
    void RconList(RCONClientConnection* conn, RCONPacket* packet, UWorld* /*w*/)
    {
        std::wstring r;
        Enqueue(3, StripAnyCmd(std::wstring(*packet->Body)), r);
        RconReply(conn, packet, r);
    }
    void RconHelp(RCONClientConnection* conn, RCONPacket* packet, UWorld* /*w*/)
    {
        RconReply(conn, packet, HelpText());
    }
    void RconDispatch(RCONClientConnection* conn, RCONPacket* packet, UWorld* /*w*/)
    {
        const std::wstring body = StripAnyCmd(TryFixUtf8Mojibake(std::wstring(*packet->Body)));
        Log::GetLog()->info("[ZeroARKTrait] RCON body = [{}]", AsaApi::Tools::Utf8Encode(body));

        //  traitfix8b（8）原来把调用方标识标成 RCON 连接对象指针 —— 那就是 F3 的根因：
        //   现实里几乎所有 RCON 工具/机器人是「一条命令一次连接」（登录→发→断），指针每连接都换，
        //   于是任务执行体打的标和下一次 `Trait 结果` 的标永远对不上 ⇒ 稳定回 OK: no results，
        //   而 ack 明明白白写着 result -> Trait jieguo（真机 5 种取法全空，见 _trait25_runtime.md F3）。
        //   trait25fix F3：RCON 侧改成全体连接共用一个标 ⇒ 重连后照样取得到自己这批回执。
        //   代价：两条并发 RCON 连接之间不再互相隔离（会取走对方排在后面的回执）；
        //   与「拿不到」相比，「拿得到但可能串」是可用的 —— 且每行都带时间戳、日志里同步有一份。
        //   游戏内管理员仍按 EOS 分标（RunJob 打的标不变），服务端控制台仍是空标取全部。
        const std::wstring caller = L"rcon";

        //  trait25fix F2：编码对照（管理侧诊断，纯内存，不碰引擎/库）—— 三种交法同一条回复里发出去，
        //   运维端按 UTF-8 看哪一行是干净中文，就把 rcon_wire 定成那种。顺带报出这条命令收到的原始码点。
        {
            const std::wstring head = body.substr(0, body.find(L' '));
            if (head == L"编码" || head == L"bianma" || head == L"encoding")
            {
                RconReplyRaw(conn, packet, RconWireSelfTest(std::wstring(*packet->Body)));
                return;
            }
        }

        std::wstring r;
        if (TryHandleQuery(body, r)) { RconReply(conn, packet, r); return; }   // 查单：直接回内容
        EnqueueDispatch(body, r, caller);
        RconReply(conn, packet, r);
    }
    // ================= v1.24.3：照 EnhancedHLNA 挂 buff（hook SpawnedPawnFor）=================
    //   原来只有"1 秒 Tick + 每 30 秒轮询扫一遍，缺了才补挂" ⇒ 玩家进服后面板要等下一轮扫描 ✗
    //   HLNA 的做法：AsaApi::GetHooks() 注册 AShooterGameMode::SpawnedPawnFor(AController*,APawn*)
    //   —— hook 名与签名**照抄 AsaApi 头文件**（GameMode.h:2648 / IHooks.h:21），不是猜的 ✓
    //   ⇒ pawn 生成那一刻就把 TraitShop_Buff 挂上 ✓
    //   铁律：hook 跑在游戏线程 ⇒ 只做轻活（查一下、挂 buff、打个标记）；
    //         绝不在里面连数据库 / 推大载荷 ✗（那是 Tick 的活）
    //   兜底不变：Tick 里那套"没有就补挂"照旧保留（hook 失败也不影响功能）✓
    void (*g_origSpawnedPawnFor)(AShooterGameMode*, AController*, APawn*) = nullptr;

    void Hook_SpawnedPawnFor(AShooterGameMode* gm, AController* ctrl, APawn* pawn)
    {
        if (g_origSpawnedPawnFor != nullptr) g_origSpawnedPawnFor(gm, ctrl, pawn);   // 先放行原逻辑
        if (!g_ui_enabled) return;
        if (g_shop_buff_class == nullptr) return;
        if (!Globals::IsInGameThread() || !ctrl || !pawn ||
            !ctrl->IsA(AShooterPlayerController::StaticClass()) ||
            !pawn->IsA(AShooterCharacter::StaticClass())) return;
        auto* pcH=static_cast<AShooterPlayerController*>(ctrl);
        auto* chH=static_cast<AShooterCharacter*>(pawn);
        if (TraitWorld::Resolve(pcH).survivor!=chH) return;
        const std::wstring eosH(*pcH->GetEOSId());
        if (eosH.empty()) return;

        // v1.24.4：**重生 / 重连时先摘掉旧 buff，再挂一个新的** —— 这是"嗝屁完打不开面板"的修法
        //   为什么不能再"已有就返回"：新 pawn 身上（或客户端那一侧）还留着旧 buff 的副本，
        //   面板拿到的一直是旧副本 ⇒ 永远不刷新 ⇒ 看起来"打不开" ✗
        //   摘旧的用 AP rimalBuff::Deactivate()（会同步到客户端）✓ —— 2026-09-24 定下的修法 ✓
        TArray<APrimalBuff*>& buffsH = chH->BuffsField();
        int removed = 0;
        // Deactivate may remove elements. Snapshot weak references, never traverse a mutating array.
        std::vector<FWeakObjectPtr> prior;
        for (int i=0;i<buffsH.Num();++i) {
            if (!IsLiveShopBuff(buffsH[i])) continue;
            FWeakObjectPtr ref{}; ref=buffsH[i]; prior.push_back(ref);
        }
        for (auto& ref:prior) {
            auto* b=static_cast<APrimalBuff*>(ref.Get());
            if (IsLiveShopBuff(b)) { b->Deactivate(); ++removed; }
        }
        TSubclassOf<APrimalBuff> cls(g_shop_buff_class);
        APrimalBuff* nb = APrimalBuff::StaticAddBuff(cls, chH, nullptr, nullptr, true);
        g_shop_push_last = 0;
        if (!eosH.empty())
        {
            std::lock_guard<std::mutex> lk(g_push_mu);
            g_force_push_left[eosH] = 8;          // 新 buff 没数据 ⇒ 无视去重多推几次
            g_last_pushed.erase(eosH);
        }
        Log::GetLog()->info("[ZeroARKTrait] hook SpawnedPawnFor -> buff {} removed_old={} eos={}",
                            (nb != nullptr ? "OK" : "FAILED"), removed, AsaApi::Tools::Utf8Encode(eosH));
    }
} // namespace

extern "C" __declspec(dllexport) void Plugin_Init()
{
    Log::Get().Init("ZeroARKTrait");
    //  traitfix8b（5）：先恢复两跳改名窗口里丢的点数文件（正式名暂缺只剩 .bak-<ts> 的情形），
    //   再谈加载 —— 不恢复的话第一次 LoadFilePoints 会把"全员 0 点"当事实
    RecoverFilePointsBak();
    LoadConfig();
    LoadTraitNames();
    { const unsigned n=UiLedgerIntent::CountPending(UiLedgerIntentDir());
      if(n==UINT_MAX) Log::GetLog()->warn("[ZeroARKTrait] UI ledger review scan failed; manual inspection required");
      else if(n>0) Log::GetLog()->warn("[ZeroARKTrait] UI ledger pending review count={}; no automatic replay",n); }
    LoadShopConfig();       // 价目表 / 恐龙价值表 / 商店设置（全部外置，零第三方依赖）
    //  traitfix4（R-03）③：启动扫描未结挂起订单 —— 能补发就补发，不能补发就退费，
    //   二选一处理掉，不许静默留着。这里只负责入队/写审计；真正的引擎动作在 Tick（Ready 后）执行。
    RecoverPendingOrders();

    // The API timer singleton also touches game_api during process teardown.
    // Use the existing main-thread timer dispatcher directly. Preserve the
    // previous one-second gate without starting a worker or replaying missed ticks.
    AsaApi::GetCommands().AddOnTimerCallback(FString(L"zeroark_trait_tick"),
        [next = std::chrono::steady_clock::time_point{}]() mutable {
            const auto now = std::chrono::steady_clock::now();
            if (now < next) return;
            next = now + std::chrono::seconds(1);
            Tick();
        });
    // v1.24.3：注册 SpawnedPawnFor hook（照 EnhancedHLNA）—— 玩家 pawn 生成那一刻就挂面板 buff
    //   hook 名与签名照抄 AsaApi 头文件（GameMode.h:2648 / IHooks.h:21）✓
    //   注册失败只记日志：Tick 里那套轮询补挂照旧兜底 ✓
    {
        auto& hooksInit = AsaApi::GetHooks();
        if (hooksInit.SetHook("AShooterGameMode.SpawnedPawnFor(AController*,APawn*)",
                                           reinterpret_cast<LPVOID>(&Hook_SpawnedPawnFor),
                                           &g_origSpawnedPawnFor))
            Log::GetLog()->info("[ZeroARKTrait] hook SpawnedPawnFor registered OK");
        else
            Log::GetLog()->warn("[ZeroARKTrait] hook SpawnedPawnFor FAILED (tick polling still covers it)");
    }

    // 命令名一律用 ASCII（ArkApi 的 RCON 派发匹配不了非 ASCII 命令名）；
    // 中文动作词放在参数里：Trait 列表 / Trait 加 / Trait 删 / Trait 帮助
    RconWireDetect();   //  trait25fix F2：先定这台机器的 RCON 回执交法，再挂命令
    AsaApi::GetCommands().AddConsoleCommand(FString(L"Trait"), &CmdDispatch);
    AsaApi::GetCommands().AddRconCommand(FString(L"Trait"), &RconDispatch);

    const std::wstring add_names[]  = { CMD_ADD };
    const std::wstring del_names[]  = { CMD_DEL };
    const std::wstring list_names[] = { CMD_LIST };
    const std::wstring help_names[] = { CMD_HELP };

    auto reg = [](const std::wstring* names, size_t n,
                  void (*con)(APlayerController*, FString*, bool),
                  void (*rcon)(RCONClientConnection*, RCONPacket*, UWorld*))
    {
        for (size_t i = 0; i < n; ++i)
        {
            AsaApi::GetCommands().AddConsoleCommand(FString(names[i].c_str()), con);
            AsaApi::GetCommands().AddRconCommand(FString(names[i].c_str()), rcon);
        }
    };

    reg(add_names,  _countof(add_names),  &CmdAdd,  &RconAdd);
    reg(del_names,  _countof(del_names),  &CmdDel,  &RconDel);
    reg(list_names, _countof(list_names), &CmdList, &RconList);
    reg(help_names, _countof(help_names), &CmdHelp, &RconHelp);

    // 玩家侧只读查询（聊天指令；可在 zerotrait.ini 关闭）
    // PIN before registration: even a failed detach + loader FreeLibrary cannot unmap this detour.
    // Consequence: this candidate cannot be hot reloaded; restart the server process to release it.
    HMODULE quote_module = nullptr;
    const bool quote_module_pinned = ::GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
        reinterpret_cast<LPCWSTR>(&Hook_QuoteNetExec), &quote_module) != 0;
    if (quote_module_pinned)
        g_quote_ui_hook_registered = AsaApi::GetHooks().SetHook(kQuoteNetExecHook,
            reinterpret_cast<LPVOID>(&Hook_QuoteNetExec), &g_origQuoteNetExec);
    else
        Log::GetLog()->error("[ZeroARKTrait] quoteui DLL pin FAILED error={}; hook not registered", GetLastError());
    g_quote_ui_active.store(g_quote_ui_hook_registered);
    if (g_quote_ui_hook_registered)
        Log::GetLog()->info("[ZeroARKTrait] quoteui NetExec hook registered (ZT_QUOTE_V1, owned-PC target)");
    else
        Log::GetLog()->error("[ZeroARKTrait] quoteui NetExec hook registration FAILED; quote requests unavailable");
    AsaApi::GetCommands().AddChatCommand(FString(L"trait"), &ChatQuery);
    AsaApi::GetCommands().AddChatCommand(FString(L"词条"), &ChatQuery);

    Log::GetLog()->info("[ZeroARKTrait] plugin initialized (api version {})", AsaApi::Tools::GetApiVersion());
}

extern "C" __declspec(dllexport) void Plugin_Unload()
{
    if (kUiPurchaseTransactionReady) { UiMainDispatcher().Stop(); UiIoWorker().Stop(); }
    AsaApi::GetCommands().RemoveOnTimerCallback(FString(L"zeroark_trait_tick"));
    // v1.24.3：撤掉 hook（别留悬空 detour）
    {
        auto& hooksUn = AsaApi::GetHooks();
        if (g_origSpawnedPawnFor != nullptr)
            hooksUn.DisableHook("AShooterGameMode.SpawnedPawnFor(AController*,APawn*)",
                                 reinterpret_cast<LPVOID>(&Hook_SpawnedPawnFor));
    }

    const std::wstring all_names[] = {
        L"Trait",
        CMD_ADD, CMD_DEL, CMD_LIST, CMD_HELP
    };
    for (size_t i = 0; i < _countof(all_names); ++i)
    {
        AsaApi::GetCommands().RemoveConsoleCommand(FString(all_names[i].c_str()));
        AsaApi::GetCommands().RemoveRconCommand(FString(all_names[i].c_str()));
    }
    g_quote_ui_active.store(false);
    if (g_quote_ui_hook_registered)
    {
        const bool removed = AsaApi::GetHooks().DisableHook(kQuoteNetExecHook, reinterpret_cast<LPVOID>(&Hook_QuoteNetExec));
        if (removed) { g_quote_ui_hook_registered = false; g_origQuoteNetExec = nullptr; }
        else Log::GetLog()->error("[ZeroARKTrait] quoteui NetExec hook removal FAILED; DLL pinned, disabled handler retains original trampoline until process exit; restart required");
    }
    { std::lock_guard<std::mutex> lk(g_quote_ui_mu); g_quote_ui_pending.clear(); g_quote_ui_last.clear(); g_status_ui_last.clear(); }
    { std::lock_guard<std::mutex> lk(g_push_mu); g_cold_status.Clear(); }
    AsaApi::GetCommands().RemoveChatCommand(FString(L"trait"));
    AsaApi::GetCommands().RemoveChatCommand(FString(L"词条"));

    Log::GetLog()->info("[ZeroARKTrait] plugin unloaded");
}
