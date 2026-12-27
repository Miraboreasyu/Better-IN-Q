// ============================================================================
//  inq.cpp —— INQ.CT 的移植
//
//  两个上下文钩子（ApplyResetAndEquip / QuestLoad）跑在游戏线程里，逻辑和 CT
//  的汇编逐路径对应，连「改了寄存器再直接返回」的分支也照搬 —— 游戏后续代码
//  看到的寄存器值必须和用 CT 时一样。CT 里用 db 手写的相对跳转，按字节数核对过，
//  跳到的就是注释里写的 Z / Y / [Restart],0 那几处。
// ============================================================================
#include "inq.h"

#include "earfix.h"
#include "game.h"
#include "gamedata.h"
#include "hook.h"
#include "meal_roster.h"
#include "palico_apply.h"
#include "i18n.h"
#include "log.h"
#include "canteen_rules.h"
#include "chat_once.h"
#include "restart_watchdog.h"

#include <windows.h>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace inq {

State g;

namespace {

using namespace game;
using hook::Ctx;

bool g_ready = false;
// 运行时总闸：钩子永久驻留，Dormant 时所有游戏侧回调纯旁路。
std::atomic<bool> g_enabled{false};
std::atomic<bool> g_palicoEnabled{false};
// Only commands constructed by BIQ use this private callable table. Native UI
// commands and all three reads of save+140415 remain completely unchanged.
std::atomic<bool> g_itemCommandOverride{false};
struct ItemCommand { std::uintptr_t table; std::uint32_t index, mode; };
static_assert(sizeof(ItemCommand) == 16, "game small-callable storage is 16 bytes");
using ItemCommandInvoke = void (*)(const ItemCommand*, void*, std::uintptr_t*);
using ItemApply = void (*)(std::uintptr_t, int, int);
ItemApply g_itemApply = nullptr;
ItemCommandInvoke g_itemOriginalInvoke = nullptr;
alignas(16) std::uintptr_t g_itemCommandTable[6]{};
ItemCommand* CopyItemCommand(const ItemCommand* source, ItemCommand* target)
{
    *target = *source;
    return target;
}
constexpr std::uint32_t kExplicitHubItem = 0x80000000u;
bool EnsureItemCommand();
bool ItemCommandContext();
bool SafeImmediateEquip();
std::atomic<int> g_departureItem{0};
std::atomic<std::uintptr_t> g_departureSlot{0};
std::atomic<bool> g_departureItemsEnabled{false};
std::atomic<bool> g_restartItemFromHub{false};
std::atomic<int> g_restartDepartureItem{0};
std::atomic<std::uintptr_t> g_restartDepartureSlot{0};
void ApplyDepartureItems(int display, std::uintptr_t slot);
void OnRestartItemDeparture();
void OnItemDeparture(Ctx*);
void InvokeItemCommand(const ItemCommand*, void*, std::uintptr_t*);

std::atomic<unsigned> g_inflight{0};
// 汇编 call gate 不能直接操作 std::atomic；用 Interlocked 指令维护这两个 32 位闸门。
alignas(4) volatile std::int32_t g_gateEnabled = 0;
alignas(4) volatile std::int32_t g_gateInflight = 0;

class ActiveCall {
public:
    ActiveCall()
    {
        if (!g_enabled.load(std::memory_order_seq_cst)) return;
        g_inflight.fetch_add(1, std::memory_order_seq_cst);
        if (g_enabled.load(std::memory_order_seq_cst)) active_ = true;
        else g_inflight.fetch_sub(1, std::memory_order_seq_cst);
    }
    ~ActiveCall() { if (active_) g_inflight.fetch_sub(1, std::memory_order_seq_cst); }
    explicit operator bool() const { return active_; }
private:
    bool active_ = false;
};

void InvokeItemCommand(const ItemCommand* command, void* arg, std::uintptr_t* owner)
{
    ActiveCall call;
    // A queued BIQ callable can be consumed after reset has begun. Never fall
    // through to the native GUI handler during that unsafe window.
    if (call && !ItemCommandContext()) {
        Log("item command: discarded during reset/loading or unknown scene");
        return;
    }
    if (call && ((command->mode & kExplicitHubItem) || g_itemCommandOverride.load(std::memory_order_acquire)) &&
        g_enabled.load(std::memory_order_acquire) && command->index < 80 &&
        owner && *owner && Rd<std::uintptr_t>(*owner) == EXE + 0x3460220 && g_itemApply) {
        // 141d37cc0 -> 141d3a2c0 -> 141d38110. Third argument 0 is
        // the native 'yes / include radial' path, 1 leaves radial unchanged.
        if ((command->mode & kExplicitHubItem) && !SafeImmediateEquip()) return;
        g_itemApply(*owner, int(command->index), (command->mode & ~kExplicitHubItem) ? 1 : 0);
        return;
    }
    // Queued before disabling: retain the native callable contract, including
    // the user's own confirmation policy. Never broaden a native request.
    if (g_itemOriginalInvoke) g_itemOriginalInvoke(command, arg, owner);
}

// 「刚进去的那一关」。游戏自己记着最后一次进的任务（不管是我们重开的还是玩家在柜台接的），
// Tick 里发现变了就存进来，主循环用 TakeEnteredQuest() 取走、写进全局任务。
std::atomic<int> g_enteredQuest{0};
// 只用于面板主动选择的立即换装；不与重开的装备待办共用，避免改变重开状态机。
// 主循环发布，游戏线程消费；后一次选择覆盖前一次，0 取消尚未提交的请求。
std::atomic<int> g_pendingEquipApply{0};
std::atomic<bool> g_externalAllowInQuest{false};
int g_enteredSeen = 0;   // 只在游戏线程里读写
// Process lifetime: cancellation, slot switches and Dormant must not reset this.
bool g_warnedUnsafeEquip = false;
std::atomic<bool> g_deferredUnsafeEquipWarning{false};
bool g_haveFoodOption = false;
int g_lastFoodOption = 0;

// Fail closed: InScene also includes hubs and is not a quest-state classifier.
// 0xD is exploration, not a proven safe equipment-apply context.
bool SafeImmediateEquip()
{
    const std::uintptr_t q = P(pQuest);
    const std::uintptr_t ui = Ui();
    const std::uintptr_t load = ui ? P(ui + 0x20) : 0;
    return q && Readable(q + 0x38, 4) && Rd<std::uint32_t>(q + 0x38) == 1 &&
           load && Readable(load + 0x1D04, 4) && Rd<std::uint32_t>(load + 0x1D04) == 0;
}

bool ItemCommandContext()
{
    if (g.restart != 0) return false;
    const auto q = P(pQuest);
    const auto ui = Ui();
    const auto load = ui ? P(ui + 0x20) : 0;
    if (!q || !Readable(q + 0x38, 4) || !load || !Readable(load + 0x1D04, 4)) return false;
    const auto stage = Rd<std::uint32_t>(q + 0x38);
    return (stage == 1 || stage == 2 || stage == 0xD) && Rd<std::uint32_t>(load + 0x1D04) == 0;
}

// Worker request paths only; never invoke the game's chat function in a hook.
void WarnUnsafeEquipOnce()
{
    if (g_warnedUnsafeEquip) return;
    g_warnedUnsafeEquip = true;
    ChatOnce(ChatNotice::UnsafeEquip, i18n::Tr("因局内换装备有炸房风险，仅更换道具套装；如需更换装备，请自行前往帐篷。",
                  "Changing equipment during a quest can crash the session; only the item loadout will change. To change equipment, please use a tent.",
                  "クエスト中の装備変更はセッションがクラッシュする恐れがあるため、アイテムセットのみ変更します。装備を変更する場合はテントをご利用ください。"));
}

enum MsgBit : std::uint32_t {
    kMsgEquip = 1,
    kMsgQuest = 2,
    kMsgCant = 4,
    kMsgWindow = 8,
    kMsgNoQuest = 16,
    kMsgNetError = 32
};

// Pure read-only predicates verified against MHW:I 15.23 sMhGUI::update (0x141ad9d20)
// and sMhNetwork offline popup flow (0x141b046b0 / 0x140257196).
// Safe on both game-thread hooks and the worker thread.
bool IsNetworkErrorWindowOpenOrQueued()
{
    const std::uintptr_t gui = P(pUiBase);
    if (!gui) return false;
    if (Readable(gui + kGuiNetErrorQueueCount, sizeof(std::uint32_t)) &&
        Rd<std::uint32_t>(gui + kGuiNetErrorQueueCount) != 0)
        return true;
    if (Readable(gui + kGuiNetErrorWindowOpen, 1) &&
        Rd<std::uint8_t>(gui + kGuiNetErrorWindowOpen) != 0)
        return true;
    if (Readable(gui + kGuiPluralNetWindowOpen, 1) &&
        Rd<std::uint8_t>(gui + kGuiPluralNetWindowOpen) != 0)
        return true;
    // Live checks close the same-frame gap before sMhGUI::update refreshes 0x146C1/0x146C5.
    const std::uintptr_t errWin = P(gui + kGuiNetErrorWindow);
    if (errWin && Readable(errWin + 0xC, 1) && (Rd<std::uint8_t>(errWin + 0xC) & 0xEU) != 0 &&
        Readable(errWin + 0x2298, sizeof(std::uint32_t)) &&
        (Rd<std::uint32_t>(errWin + 0x2298) & 0x80000011U) != 0)
        return true;
    const std::uintptr_t pluralWin = P(gui + kGuiPluralNetWindow);
    if (pluralWin && Readable(pluralWin + 0xC, 1) && (Rd<std::uint8_t>(pluralWin + 0xC) & 0xEU) != 0) {
        if (Readable(pluralWin + 0x2298, sizeof(std::uint32_t)) &&
            (Rd<std::uint32_t>(pluralWin + 0x2298) & 0x80000011U) != 0)
            return true;
        if (Readable(pluralWin + 0x2C68, sizeof(std::uint64_t)) &&
            Rd<std::uint64_t>(pluralWin + 0x2C68) > 0)
            return true;
    }
    return false;
}

bool IsOfflineTransitionPending()
{
    const std::uintptr_t net = P(pMhNetwork);
    return net && Readable(net + kNetOfflinePopupPending, 1) &&
           Rd<std::uint8_t>(net + kNetOfflinePopupPending) != 0;
}

// Tracks the exact uGUITicketWindow instance armed with BIQ's kQuestAcceptCmd
// so a concurrent network error can disarm only our own injected accept.
std::atomic<std::uintptr_t> g_armedAcceptObj{0};

// 本机玩家猫饭（8 个数）在名册里的地址（见 meal_roster.h）。找不到返回 0。
// 暂时不在册（正在重新登记）时，上次那一格还空着就先用它。
std::atomic<int> g_mealSlot{Roster::kLegacySlot};
std::uintptr_t MealAddr()
{
    const std::uintptr_t pf = P(pFood);
    if (!pf || !Readable(pf, Roster::kBytes)) return 0;
    const auto* r = reinterpret_cast<const std::uint8_t*>(pf);
    const int i = Roster::LocalSlot(r);
    const int prev = g_mealSlot.load(std::memory_order_relaxed);
    if (i >= 0) {
        if (i != prev) Log("meal: local player at roster slot %d", i);
        g_mealSlot.store(i, std::memory_order_relaxed);
        return pf + Roster::MealOffset(i);
    }
    if (Roster::Used(r, prev)) return 0;
    return pf + Roster::MealOffset(prev);
}
// Set when a direct restart (BaseLoad2 skipped loadStage(hub)) is aborted by a
// network error or stuck in post-ExitQuest black screen on a non-hub map.
std::atomic<bool> g_pendingHubReturn{false};

using AreaSetSpawnFn = void(__fastcall*)(std::uintptr_t, std::uint32_t);
using AreaLoadStageFn = void(__fastcall*)(std::uintptr_t, std::uint32_t, std::uint8_t);
using QuestCancelAcceptedFn = void(__fastcall*)(std::uintptr_t);
AreaSetSpawnFn g_areaSetSpawnFn = nullptr;
AreaLoadStageFn g_areaLoadStageFn = nullptr;
QuestCancelAcceptedFn g_questCancelAcceptedFn = nullptr;

bool IsHubOrRoomStage(std::uint32_t id) noexcept
{
    return (id >= 0x12D && id <= 0x132) || (id >= 0x1F5 && id <= 0x1F7) || id == 0x1FA;
}

bool IsHubTownStage(std::uint32_t id) noexcept
{
    return (id >= 0x12D && id <= 0x12F) || (id >= 0x131 && id <= 0x132);
}

std::uint32_t PickReturnHubStage(std::uintptr_t q, std::uintptr_t area) noexcept
{
    if (q && Readable(q + 0x293D0, 4)) {
        const std::uint32_t ret = Rd<std::uint32_t>(q + 0x293D0);
        if (IsHubTownStage(ret)) return ret;
    }
    if (area && Readable(area + kAreaPrevId, 4)) {
        const std::uint32_t prev = Rd<std::uint32_t>(area + kAreaPrevId);
        if (IsHubTownStage(prev)) return prev;
    }
    return 0x12DU; // Astera
}

bool ShouldRecoverHubLoad(std::uintptr_t q, std::uintptr_t area) noexcept
{
    if (!q || !area || !Readable(q + 0x38, 4) || !Readable(q + 0x4C, 4) ||
        !Readable(q + 0x54, 4) || !Readable(area + kAreaCurId, 4) ||
        !Readable(area + kAreaStageLoadPending, 1) ||
        !Readable(area + kAreaReturnTitle, 1) ||
        !Readable(area + kAreaReturnTitleStep, 4))
        return false;
    const std::uint32_t st = Rd<std::uint32_t>(q + 0x38);
    const std::uint32_t qid = Rd<std::uint32_t>(q + 0x4C);
    const std::uint32_t res = Rd<std::uint32_t>(q + 0x54);
    const std::uint32_t cur = Rd<std::uint32_t>(area + kAreaCurId);
    const bool validQuestState = (qid == 0xFFFFFFFFU && res == 0U) ||
                                 (qid != 0xFFFFFFFFU && res == 1U);
    return st == 1U && validQuestState && cur != 0U && !IsHubOrRoomStage(cur) &&
           Rd<std::uint8_t>(area + kAreaStageLoadPending) == 0U &&
           Rd<std::uint8_t>(area + kAreaReturnTitle) == 0U &&
           Rd<std::uint32_t>(area + kAreaReturnTitleStep) == 0U;
}

bool ResolveHubReturnFns() noexcept
{
    if (!g_areaSetSpawnFn) {
        static const std::uint8_t kSig[] = {0x89, 0x91, 0xD0, 0xD2, 0x00, 0x00, 0xC3};
        if (Readable(kFnAreaSetSpawn, sizeof(kSig)) &&
            std::memcmp(reinterpret_cast<const void*>(kFnAreaSetSpawn), kSig, sizeof(kSig)) == 0)
            g_areaSetSpawnFn = reinterpret_cast<AreaSetSpawnFn>(kFnAreaSetSpawn);
    }
    if (!g_areaLoadStageFn) {
        static const std::uint8_t kSig[] = {0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x6C, 0x24, 0x18, 0x57, 0x48};
        if (Readable(kFnAreaLoadStage, sizeof(kSig)) &&
            std::memcmp(reinterpret_cast<const void*>(kFnAreaLoadStage), kSig, sizeof(kSig)) == 0)
            g_areaLoadStageFn = reinterpret_cast<AreaLoadStageFn>(kFnAreaLoadStage);
    }
    if (!g_questCancelAcceptedFn) {
        static const std::uint8_t kSig[] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x70, 0x83, 0xB9, 0xF0, 0x2F, 0x01, 0x00};
        if (Readable(kFnQuestCancelAccepted, sizeof(kSig)) &&
            std::memcmp(reinterpret_cast<const void*>(kFnQuestCancelAccepted), kSig, sizeof(kSig)) == 0)
            g_questCancelAcceptedFn = reinterpret_cast<QuestCancelAcceptedFn>(kFnQuestCancelAccepted);
    }
    return g_areaSetSpawnFn && g_areaLoadStageFn;
}

bool TryRecoverHubReturnGameThread(const char* why);

inline void SetMsgBit(std::uint32_t bit) noexcept
{
    ::InterlockedOr(reinterpret_cast<volatile LONG*>(&g.message), static_cast<LONG>(bit));
}

inline std::uint32_t TakeMsgBits() noexcept
{
    return static_cast<std::uint32_t>(
        ::InterlockedExchange(reinterpret_cast<volatile LONG*>(&g.message), 0));
}

// Read-only forensic snapshot for network-error / black-screen investigations.
// Never mutates game memory and tolerates null/unmapped singletons cleanly.
void LogResetDiag(const char* tag)
{
    const std::uintptr_t gui = P(pUiBase);
    const std::uintptr_t ui = gui ? P(gui + 0x278) : 0;
    const std::uintptr_t load = ui ? P(ui + 0x20) : 0;
    const std::uintptr_t q = P(pQuest);
    const std::uintptr_t area = P(pMhArea);
    const std::uintptr_t fade = P(pMhFade);
    const std::uintptr_t net = P(pMhNetwork);

    const std::int32_t qSt = (q && Readable(q + 0x38, 4)) ? static_cast<std::int32_t>(Rd<std::uint32_t>(q + 0x38)) : -1;
    const std::int32_t qId = (q && Readable(q + 0x4C, 4)) ? static_cast<std::int32_t>(Rd<std::uint32_t>(q + 0x4C)) : -1;
    const std::int32_t qRes = (q && Readable(q + 0x54, 4)) ? static_cast<std::int32_t>(Rd<std::uint32_t>(q + 0x54)) : -1;
    const std::int32_t qResEnd = (q && Readable(q + 0x58, 4)) ? static_cast<std::int32_t>(Rd<std::uint32_t>(q + 0x58)) : -1;
    const std::uint32_t qDest = (q && Readable(q + 0x291D4, 4)) ? Rd<std::uint32_t>(q + 0x291D4) : 0xFFFFFFFFU;
    const unsigned ovE9 = (q && Readable(q + 0x131E9, 1)) ? Rd<std::uint8_t>(q + 0x131E9) : 0U;
    const unsigned ovEA = (q && Readable(q + 0x131EA, 1)) ? Rd<std::uint8_t>(q + 0x131EA) : 0U;
    const unsigned ovEB = (q && Readable(q + 0x131EB, 1)) ? Rd<std::uint8_t>(q + 0x131EB) : 0U;
    const unsigned ovF0 = (q && Readable(q + 0x131F0, 1)) ? Rd<std::uint8_t>(q + 0x131F0) : 0U;

    const std::int32_t loadVal = (load && Readable(load + 0x1D04, 4)) ? static_cast<std::int32_t>(Rd<std::uint32_t>(load + 0x1D04)) : -1;

    const std::uint32_t aCur = (area && Readable(area + kAreaCurId, 4)) ? Rd<std::uint32_t>(area + kAreaCurId) : 0U;
    const std::uint32_t aPrev = (area && Readable(area + kAreaPrevId, 4)) ? Rd<std::uint32_t>(area + kAreaPrevId) : 0U;
    const std::uint32_t aReq = (area && Readable(area + kAreaPendingStageId, 4)) ? Rd<std::uint32_t>(area + kAreaPendingStageId) : 0U;
    const unsigned aLoadReq = (area && Readable(area + kAreaStageLoadPending, 1)) ? Rd<std::uint8_t>(area + kAreaStageLoadPending) : 0U;
    const unsigned a314 = (area && Readable(area + kAreaReturnTitle, 1)) ? Rd<std::uint8_t>(area + kAreaReturnTitle) : 0U;
    const std::uint32_t a318 = (area && Readable(area + kAreaReturnTitleStep, 4)) ? Rd<std::uint32_t>(area + kAreaReturnTitleStep) : 0U;
    const unsigned a31c = (area && Readable(area + kAreaPauseFlag, 1)) ? Rd<std::uint8_t>(area + kAreaPauseFlag) : 0U;
    const std::uint32_t aPt = (area && Readable(area + kAreaPtrCount, 4)) ? Rd<std::uint32_t>(area + kAreaPtrCount) : 0U;
    int top38 = -1;
    if (area && aPt > 0 && aPt <= 8) {
        const std::uintptr_t top = P(area + kAreaStackBase + std::uintptr_t(aPt - 1) * 8);
        if (top && Readable(top + 0x38, 1)) top38 = Rd<std::uint8_t>(top + 0x38);
    }

    const unsigned f50 = (fade && Readable(fade + kFadeBlackFlag, 1)) ? Rd<std::uint8_t>(fade + kFadeBlackFlag) : 0U;
    const unsigned f54 = (fade && Readable(fade + kFadeState, 1)) ? Rd<std::uint8_t>(fade + kFadeState) : 0U;
    const float f74 = (fade && Readable(fade + kFadeTimer, 4)) ? Rd<float>(fade + kFadeTimer) : -1.0f;

    const std::uint32_t gQ = (gui && Readable(gui + kGuiNetErrorQueueCount, 4)) ? Rd<std::uint32_t>(gui + kGuiNetErrorQueueCount) : 0U;
    const unsigned gE = (gui && Readable(gui + kGuiNetErrorWindowOpen, 1)) ? Rd<std::uint8_t>(gui + kGuiNetErrorWindowOpen) : 0U;
    const unsigned gP = (gui && Readable(gui + kGuiPluralNetWindowOpen, 1)) ? Rd<std::uint8_t>(gui + kGuiPluralNetWindowOpen) : 0U;
    const std::uint32_t gM = (gui && Readable(gui + kGuiModalStackCount, 4)) ? Rd<std::uint32_t>(gui + kGuiModalStackCount) : 0U;

    auto readFsm = [&](std::size_t base, std::size_t slot) -> std::int32_t {
        const std::size_t off = base + slot * kNetSessionStride;
        return (net && Readable(net + off, 4)) ? static_cast<std::int32_t>(Rd<std::uint32_t>(net + off)) : -2;
    };
    auto readDrv = [&](std::size_t slot) -> std::int32_t {
        const std::uintptr_t s = net ? P(net + kNetSessionPtrBase + slot * 8) : 0;
        return (s && Readable(s + kNetDriverState, 4)) ? static_cast<std::int32_t>(Rd<std::uint32_t>(s + kNetDriverState)) : -2;
    };

    Log("diag[%s]: restart=%d opt(r=%d ao=%d ro=%d) modal=%d off=%d q(st=%d id=%d res=%d/%d dest=%u ov=%u%u%u%u) load=%d area(cur=%u prev=%u req=%u loadReq=%u d314=%u d318=%u d31c=%u pt=%u top38=%d) fade(f50=%u f54=%u f74=%.2f) gui(q=%u e=%u p=%u m=%u) net(s0=%d/%d s1=%d/%d d0=%d d1=%d)",
        tag ? tag : "?", static_cast<int>(g.restart),
        static_cast<int>(g.optReset), static_cast<int>(g.optAcceptOnly), static_cast<int>(g.optResetOnly),
        IsNetworkErrorWindowOpenOrQueued() ? 1 : 0, IsOfflineTransitionPending() ? 1 : 0,
        qSt, qId, qRes, qResEnd, qDest, ovE9, ovEA, ovEB, ovF0,
        loadVal,
        aCur, aPrev, aReq, aLoadReq, a314, a318, a31c, aPt, top38,
        f50, f54, static_cast<double>(f74),
        gQ, gE, gP, gM,
        readFsm(kNetSessionFsmBase, 0), readFsm(kNetSessionSubFsmBase, 0),
        readFsm(kNetSessionFsmBase, 1), readFsm(kNetSessionSubFsmBase, 1),
        readDrv(0), readDrv(1));
}

void AbortForNetworkError(const char* where = "unknown")
{
    LogResetDiag(where);
    g.optResetOnly = 0;
    g.equipLoadout = 0;
    g.palicoLoadout = 0;
    g.restart = 0;
    SetMsgBit(kMsgNetError);
}

bool TryRecoverHubReturnGameThread(const char* why)
{
    const std::uintptr_t q = P(pQuest);
    const std::uintptr_t area = P(pMhArea);
    if (!ShouldRecoverHubLoad(q, area)) return false;
    if (!ResolveHubReturnFns()) {
        Log("network error recovery: hub return skipped (function signature mismatch) [%s]", why ? why : "?");
        return false;
    }
    const std::uint32_t cur = Rd<std::uint32_t>(area + kAreaCurId);
    const std::uint32_t hub = PickReturnHubStage(q, area);
    const std::uint32_t qid = Rd<std::uint32_t>(q + 0x4C);
    const std::uint32_t res = Rd<std::uint32_t>(q + 0x54);
    if (qid != 0xFFFFFFFFU && res == 1U && g_questCancelAcceptedFn) {
        g_questCancelAcceptedFn(q);
    }
    g_areaSetSpawnFn(area, 1U);
    g_areaLoadStageFn(area, hub, 0U);
    Log("network error recovery: triggered hub return %u->%u (prev qid=%u res=%u) [%s]",
        cur, hub, qid, res, why ? why : "?");
    return true;
}

void DisarmInjectedQuestAccept(std::uintptr_t o)
{
    if (!o) return;
    if (!Readable(o + 0x2930, 8) || !Readable(o + 0x2968, 8) || !Readable(o + 0x2AC8, 4))
        return;
    if (Rd<std::uint64_t>(o + 0x2930) != kQuestAcceptCmd ||
        Rd<std::uint64_t>(o + 0x2968) != o + 0x2930)
        return;
    // Clear callable pointer before 0x141efc2a0 invokes it, then set a tiny
    // positive timer so the native loop skips the callback and calls FUN_141fb7cc0(o, 0).
    // Note: o+0x2930 is inline storage inside o, so zeroing o+0x2968 does not leak.
    Wr<std::uint64_t>(o + 0x2968, 0);
    Wr<std::uint64_t>(o + 0x2930, 0);
    Wr<float>(o + 0x2AC8, 0.0001f);
}

const char* NetworkErrorCancelText()
{
    return i18n::Tr("Better-IN-Q：检测到网络错误，已取消自动重开（返回据点后可再试）",
                    "Better-IN-Q: network error detected; auto-restart cancelled (retry after returning to hub)",
                    "Better-IN-Q：ネットワークエラーを検出したため自動再開を中止しました（拠点に戻ってから再試行できます）");
}

// ---------------------------------------------------------------------------
//  ApplyResetAndEquip：原指令 mov rcx,rbx ; call [rax+70]
//  只在 ax==71D0（任意正在播放的 cGUIInstAnimation）时动态锚定一个实例介入：
//    · 不再硬编码堆对象低 16 位地址（0x02A0），避免前置 mod 改变启动内存布局后失效
//    · 直接在游戏线程按 __fastcall 调用目标虚函数，不再劫持 msgPlay 的寄存器现场
//    · 同一帧只推进一次：有待套用装备先换装，否则已请求重开时触发游戏重置
// ---------------------------------------------------------------------------
using EquipApplyFn = void(__fastcall*)(std::uintptr_t);
using ResetApplyFn = void(__fastcall*)(std::uintptr_t, float);
EquipApplyFn g_equipApplyFn = nullptr;
ResetApplyFn g_resetApplyFn = nullptr;

std::uintptr_t g_guiAnchorAnim = 0;
std::uint64_t  g_guiAnchorSeenMs = 0;
constexpr std::uint64_t kGuiAnchorStaleMs = 100;

EquipApplyFn ResolveEquipApplyFn()
{
    if (g_equipApplyFn) return g_equipApplyFn;
    const std::uintptr_t fn = Rd<std::uintptr_t>(kVtEquipApply + 0x70);
    if (fn && Readable(fn, 1)) g_equipApplyFn = reinterpret_cast<EquipApplyFn>(fn);
    return g_equipApplyFn;
}

ResetApplyFn ResolveResetApplyFn()
{
    if (g_resetApplyFn) return g_resetApplyFn;
    const std::uintptr_t fn = Rd<std::uintptr_t>(kVtReset + 0x70);
    if (fn && Readable(fn, 1)) g_resetApplyFn = reinterpret_cast<ResetApplyFn>(fn);
    return g_resetApplyFn;
}

void CantQ()
{
    SetMsgBit(kMsgCant);
    g.restart = 0;
}

void OnApplyResetAndEquip(Ctx* c)
{
    ActiveCall call;
    if (!call) return;
    if ((c->rax & 0xFFFF) != 0x71D0) return;
    if (g_pendingHubReturn.exchange(false, std::memory_order_acq_rel)) {
        TryRecoverHubReturnGameThread("on_apply_pending");
    }
    if (g.equipLoadout == 0 && g.restart != 1 &&
        g_pendingEquipApply.load(std::memory_order_relaxed) == 0) return;

    const std::uint64_t nowMs = ::GetTickCount64();
    if (g_guiAnchorAnim != 0 && c->rbx != g_guiAnchorAnim) {
        if (nowMs - g_guiAnchorSeenMs < kGuiAnchorStaleMs) return;
        g_guiAnchorAnim = c->rbx;
    } else if (g_guiAnchorAnim == 0) {
        g_guiAnchorAnim = c->rbx;
    }
    g_guiAnchorSeenMs = nowMs;

    // 立即换装也只能借同一个游戏线程落点提交；读盘或 UI 指针链未就绪时保留请求。
    // 重开仍优先使用它原有的装备队列，不能在重置/接取流程中插入面板换装。
    int immediate = 0;
    if (g.equipLoadout == 0 && g.restart == 0) {
        immediate = g_pendingEquipApply.load(std::memory_order_acquire);
        if (immediate != 0) {
            // A hub-side request may reach this callback only after quest entry.
            // Cancel it rather than carrying an unsafe selection back to a hub.
            // Explicit API requests with BETTERINQ_LOADOUT_ALLOW_IN_QUEST opt into in-quest apply.
            if (!SafeImmediateEquip() &&
                !g_externalAllowInQuest.load(std::memory_order_acquire)) {
                if (g_pendingEquipApply.compare_exchange_strong(immediate, 0, std::memory_order_acq_rel)) {
                    g_externalAllowInQuest.store(false, std::memory_order_release);
                    g_deferredUnsafeEquipWarning.store(true, std::memory_order_release);
                }
                return;
            }
            const std::uintptr_t ui = Ui();
            const std::uintptr_t load = ui ? P(ui + 0x20) : 0;
            const std::uintptr_t slot = SaveSlot();
            const std::uintptr_t equipUi = ui ? P(ui + 0x310) : 0;
            const std::uintptr_t a60 = ui ? P(ui + 0x60) : 0;
            const std::uintptr_t pageUi = equipUi ? P(equipUi + 0x2960) : 0;
            const std::uintptr_t indexUi = equipUi ? P(equipUi + 0x2958) : 0;
            const std::uintptr_t equipObject = a60 ? P(a60 + 0x470) : 0;
            if (!load || !Readable(load + 0x1D04, 4) || Rd<std::uint32_t>(load + 0x1D04) != 0 || !slot ||
                !equipUi || a60 < 0x80 || !pageUi || !indexUi || equipObject < 0x5E0 ||
                !Readable(slot + 0x10CCF4 + std::uintptr_t(immediate - 1) * 0x2B0, 4) ||
                !Readable(pageUi + 0x240, 4) || !Readable(indexUi + 0x274, 4) ||
                !Readable(a60 - 0x80 + 0x2A28, 0x40)) return;
            if (!g_pendingEquipApply.compare_exchange_strong(immediate, 0, std::memory_order_acq_rel)) return;
            g_externalAllowInQuest.store(false, std::memory_order_release);
        }
    }

    // ---------------- 装备套装 ----------------
    if (g.equipLoadout != 0 || immediate != 0) {
        const std::uint32_t n = immediate ? (std::uint32_t)immediate : (std::uint32_t)g.equipLoadout;
        if (!immediate) g.equipLoadout = 0;
        if (n > 224) { SetMsgBit(kMsgEquip); return; }           // popp：寄存器原样
        const std::uintptr_t slot = SaveSlot();
        if (!slot) { SetMsgBit(kMsgEquip); return; }
        const std::uint32_t i = n - 1;
        if (Rd<std::uint32_t>(slot + std::uintptr_t(i) * 0x2B0 + 0x10CCF4) == 0xFFFFFFFF) {
            SetMsgBit(kMsgEquip);                                  // 这一格没放武器 = 空套装
            return;
        }
        const std::uint32_t page = i / 8, idx = i % 8;
        const std::uintptr_t ui = Ui();
        const std::uintptr_t equipUi = ui ? P(ui + 0x310) : 0;
        const std::uintptr_t a60 = ui ? P(ui + 0x60) : 0;
        const EquipApplyFn applyFn = ResolveEquipApplyFn();
        if (!equipUi || a60 < 0x80 || !applyFn) { SetMsgBit(kMsgEquip); return; }
        const std::uintptr_t rbx = P(a60 + 0x470);
        if (rbx < 0x5E0) { SetMsgBit(kMsgEquip); return; }
        std::uintptr_t r10 = P(equipUi + 0x2960);
        Wr<std::uint32_t>(r10 + 0x240, page);
        r10 = P(equipUi + 0x2958);
        Wr<std::uint32_t>(r10 + 0x274, idx);
        const std::uintptr_t rdi = a60 - 0x80;
        Wr<std::uint64_t>(rdi + 0x2A60, rdi + 0x2A28);
        Wr<std::uint64_t>(rdi + 0x2A30, equipUi);
        Wr<std::uint64_t>(rdi + 0x2A28, kEquipCmd);
        applyFn(rbx);
        return;
    }

    // ---------------- 重开 ----------------
    if (g.restart != 1) return;
    if (IsNetworkErrorWindowOpenOrQueued()) { AbortForNetworkError("on_apply_modal"); return; }
    const std::uintptr_t ui = Ui();
    if (!ui) { LogResetDiag("on_apply_no_ui"); CantQ(); return; }
    const std::uintptr_t load = P(ui + 0x20);
    if (!load || !Readable(load + 0x1D04, 4) || Rd<std::uint32_t>(load + 0x1D04) != 0) { LogResetDiag("on_apply_loading"); CantQ(); return; }   // 正在读盘
    const std::uintptr_t q = P(pQuest);
    if (!q) { LogResetDiag("on_apply_no_quest"); CantQ(); return; }
    const std::uint32_t st = Rd<std::uint32_t>(q + 0x38);
    const bool offlinePending = IsOfflineTransitionPending();

    if (st == 4) {                                                     // skipR：结算画面
        if (Rd<std::uint32_t>(q + 0x58) != 4) { LogResetDiag("on_apply_st4_bad58"); CantQ(); return; }
        Wr<float>(q + 0x131A0, 3601.0f);                               // 把结算计时拨到头
        return;                                                        // restart 保持 1，回据点后接着走
    }
    if (st == 5) {                                                     // skipR2
        if (Rd<std::uint32_t>(q + 0x58) != 4) { LogResetDiag("on_apply_st5_bad58"); CantQ(); return; }
        Wr<std::uint32_t>(q + 0x38, 7);
        g.restart = 0;
        return;
    }
    // 在据点 / 调查：只重置没有可重置的任务，直接收工（不然会顺着去接任务）
    if (st == 1 || st == 0xD) {
        if (offlinePending) { AbortForNetworkError("on_apply_hub_offline"); return; }
        // The original DLL calls the game's apply routine itself. Do not infer
        // success from this callback's timing, or apply during an expedition.
        if (g.palicoLoadout > 0) {
            const int requested = g.palicoLoadout;
            g.palicoLoadout = 0; // consume once; never carry a failed request into another scene
            if (st == 1 && g_palicoEnabled.load(std::memory_order_acquire)) {
                std::string palicoError;
                if (!palico::ApplyLoadoutOnly(requested, palicoError))
                    Log("palico: loadout at restart: %s", palicoError.c_str());
                else Log("palico: game apply returned for loadout %d (equipment outcome not verified)", requested);
            }
        }
        if (g.optResetOnly) {
            LogResetDiag("on_apply_no_quest_resetonly");
            g.optResetOnly = 0;
            g.restart = 0;
            SetMsgBit(kMsgNoQuest);
            return;
        }
        g.restart = 3;
        return;
    }
    if (st != 2 || Rd<std::uint32_t>(q + 0x54) != 2) { LogResetDiag("on_apply_bad_state"); CantQ(); return; }   // 不在任务里

    // 先验证所有必要对象与重置函数均有效，再提交状态与执行重置（避免暴露瞬态无效 restart 值）
    const std::uintptr_t a = P(ui + 0xA8);
    if (a < 0xB0) { LogResetDiag("on_apply_no_menu"); CantQ(); return; }
    const std::uintptr_t rdi = a - 0xB0;
    const std::uintptr_t rsi = P(a + 0x260);
    const ResetApplyFn resetFn = ResolveResetApplyFn();
    if (!rsi || !resetFn) { LogResetDiag("on_apply_no_resetfn"); CantQ(); return; }

    // optioncheck（CT：Restart+6 = 这一次只重置，用过就清掉）
    const bool resetOnly = g.optResetOnly != 0;
    g.optResetOnly = 0;
    // With a pending offline-mode popup (sMhNetwork+0x51C17), allow exiting the
    // quest back to the hub cleanly, but never skip the hub or auto-reaccept.
    std::int32_t nextRestart = (resetOnly || offlinePending) ? 0 : 3;   // 只重置：触发游戏的复位之后就收工，不接任务、不出发
    if (!resetOnly && !offlinePending && !(g.optAcceptOnly == 1 || g.optReset == 1)) nextRestart = 2;   // 直接重开：拦住回据点
    if (!resetOnly && offlinePending) SetMsgBit(kMsgNetError);
    g.restart = nextRestart;
    LogResetDiag("on_apply_before_resetfn");

    // ifquest：死了的话先补满血、把动作清零，免得重置卡在倒地状态
    const std::uintptr_t pl = P(P(pPlayerA) + 0x108);
    const std::uintptr_t hp = pl ? P(pl + 0x7670) : 0;
    if (hp && Rd<std::uint32_t>(hp + 0x64) == 0) {
        Wr<float>(hp + 0x64, 100.0f);
        Wr<std::uint32_t>(pl + 0x62B8, 0);
    }

    // resetmain：在游戏线程里直接触发游戏自己的重置函数，不改动 msgPlay 原寄存器
    // 重置等于替玩家点一下菜单里的「返回据点」。游戏点的是光标停着的那一项，不一定是第 0 项：
    // 从菜单进过名片这类界面，光标就留在那一项上，菜单关了也不归零。CT 只换第 0 项，点到的就还是名片。
    // 所以光标在哪一项，就把哪一项换成「返回据点」（移植自上游 goldenplums2003/Better-IN-Q 4eb4aa3）。
    const std::uintptr_t list = rsi + 0x1850;
    std::uint32_t cur = Readable(list + 0x1D8, 0xA0) ? Rd<std::uint32_t>(list + 0x274) : 0;
    const std::uint32_t count = Readable(list + 0x1D8, 4) ? Rd<std::uint32_t>(list + 0x1D8) : 0;
    if (cur >= (std::min<std::uint32_t>)(count, 32)) cur = 0;   // +1D8 = 一共几项
    if (Writable(list + 0x274, 4)) Wr<std::uint32_t>(list + 0x274, cur);
    Log("reset: menu cursor at item %u (of %u)", cur, count);
    Wr<std::uint64_t>(rsi + 0x2478, kResetCmd);
    Wr<std::uint64_t>(rsi + 0x2480, list);
    Wr<std::uint64_t>(rsi + 0x24B0, rsi + 0x2478);
    Wr<std::uint64_t>(rdi + 0x2AD0 + std::uintptr_t(cur) * 8, kResetCmd2);
    Wr<std::uint32_t>(rdi + 0x1DB4, 2);
    Wr<std::uint8_t>(rdi + 0x2348, 0xC9);
    Wr<float>(rsi + 0x2410, 10.0f);
    Wr<std::uint32_t>(rsi + 0x2888, 0xA);
    resetFn(rsi + 0x2270, 1.0f);
}

// ---------------------------------------------------------------------------
//  QuestLoad：原指令 test dword [rcx+2298],80000011（rcx = 任务柜台的 UI 对象）
//    restart==3 → 接任务（任务 ID 无效就用上一次的）
//    restart==4 → 出发
// ---------------------------------------------------------------------------
void Stop(Ctx* c, std::uintptr_t rax)
{
    SetMsgBit(kMsgQuest);
    g.restart = 0;
    c->rax = rax;
}

void OnQuestLoad(Ctx* c)
{
    ActiveCall call;
    if (!call) return;
    const std::uintptr_t o = c->rcx;
    const std::uintptr_t ui = Ui();

    if (g_pendingHubReturn.exchange(false, std::memory_order_acq_rel)) {
        TryRecoverHubReturnGameThread("questload_pending");
    }

    const bool netErr = IsNetworkErrorWindowOpenOrQueued() || IsOfflineTransitionPending();
    if (g_armedAcceptObj.load(std::memory_order_acquire) == o) {
        const bool stillArmed = Readable(o + 0x2930, 8) && Readable(o + 0x2968, 8) &&
                                Rd<std::uint64_t>(o + 0x2930) == kQuestAcceptCmd &&
                                Rd<std::uint64_t>(o + 0x2968) == o + 0x2930;
        if (!stillArmed) {
            g_armedAcceptObj.store(0, std::memory_order_release);
        } else if (netErr) {
            LogResetDiag("questload_disarm");
            DisarmInjectedQuestAccept(o);
            g_armedAcceptObj.store(0, std::memory_order_release);
            g.restart = 0;
            SetMsgBit(kMsgNetError);
            TryRecoverHubReturnGameThread("questload_disarm");
            return;
        }
    }

    if (g.restart == 2 && netErr) {
        LogResetDiag("questload_s2_neterr");
        g.restart = 0;
        SetMsgBit(kMsgNetError);
        return;
    }

    if (g.restart == 4) {                                              // goquest
        if (netErr) {
            LogResetDiag("questload_s4_neterr");
            g.restart = 0;
            SetMsgBit(kMsgNetError);
            TryRecoverHubReturnGameThread("questload_s4_neterr");
            return;
        }
        const std::uintptr_t r = ui ? P(ui + 0x3B8) : 0;
        if (!r) return;
        c->rax = r;
        if (Rd<std::uint8_t>(o + 0x2298) == 0xEA) { Stop(c, r); return; }
        if (Rd<std::uint32_t>(r + 0x28F0) == 0) return;
        OnRestartItemDeparture(); // before BIQ starts departure; no arrival fallback
        Wr<std::uint32_t>(r + 0x28F0, 8);                              // 出发
        const std::uintptr_t q = P(pQuest);
        c->rbx = q;
        const std::uint32_t stage = q ? Rd<std::uint32_t>(q + 0x291B0) : 0;
        // 普通地图（101~109）默认营地起始；勾了翼龙起始就不改
        if (stage > 100 && stage <= 109 && g.optWyvern != 1) Wr<std::uint32_t>(r + 0x28F8, 1);
        g.restart = 0;
        return;
    }
    if (g.restart != 3 || !ui) return;
    if (netErr) {
        LogResetDiag("questload_s3_neterr");
        g.restart = 0;
        SetMsgBit(kMsgNetError);
        TryRecoverHubReturnGameThread("questload_s3_neterr");
        return;
    }

    const std::uintptr_t load = P(ui + 0x20);
    c->rax = load;
    if (!load || !Readable(load + 0x1D04, 4) || Rd<std::uint32_t>(load + 0x1D04) != 0) return;                // 还在读盘
    const std::uintptr_t pb = P(P(pPlayerB) + 0x108);
    const std::uintptr_t q = P(pQuest);
    c->rbx = pb;
    c->rax = q;
    if (!q || !Readable(q + 0x38, 4)) return;
    const std::uint32_t st = Rd<std::uint32_t>(q + 0x38);
    // Never inject quest accept while quest teardown/post-quest is still running (even in direct restart).
    if (st != 1 && st != 0xD) return;
    if (g.optReset | g.optAcceptOnly) {                                // word [Restart+4] != 0
        if (st == 1) { if (!pb || Rd<std::uint32_t>(pb + 0x1138) != 3) return; }      // 据点：等角色站稳
        else if (st == 0xD) { if (!pb || Rd<std::uint32_t>(pb + 0x10F0) != 3) return; } // 调查：同上
    }
    // checkaccept
    const bool acceptOnly = g.optAcceptOnly == 1;
    g.restart = acceptOnly ? 0 : 4;

    // accept
    const std::uintptr_t rbx = P(ui + 0x3C8);
    c->rbx = rbx;
    if (!rbx) { Stop(c, 0); return; }
    std::uint32_t qid = g.questId;
    if (!gamedata::ValidQuestId((int)qid)) {                           // Z：用上一次的任务
        const std::uintptr_t last = P(ui + 0x3B8);
        c->rax = last;
        if (!last || !Readable(last + 0x2B94, sizeof(std::uint32_t))) { Stop(c, last); return; }
        const std::uint32_t lastId = Rd<std::uint32_t>(last + 0x2B94);
        if (lastId == 0xFFFFFFFF || !gamedata::ValidQuestId((int)lastId)) { Stop(c, last); return; }
        qid = lastId;
        g.questId = qid;
    }
    // Y
    // kQuestAcceptCmd (0x141141c40) checks [rbx + 0x2920] == 2 (Investigation mode) before reading
    // qid at [rbx + 0x292C]. If the quest board was previously left on an investigation tab with
    // [rbx + 0x2918] != 0 and [rbx + 0x2930] == 0xFFFFFFFF (-1), 0x14114a860 indexes
    // rbx + 0x2B68 + (uint64_t)0xFFFFFFFF * 0x48 without bounds checking and crashes (0xC0000005).
    if (Readable(rbx + 0x2920, sizeof(std::uint32_t)) && Rd<std::uint32_t>(rbx + 0x2920) == 2U) {
        Wr<std::uint32_t>(rbx + 0x2920, 0U);
    }
    Wr<std::uint32_t>(rbx + 0x292C, qid);
    Wr<std::uint64_t>(o + 0x2938, rbx);
    Wr<std::uint32_t>(o + 0x2940, 0xFFFFFFFF);
    Wr<std::uint64_t>(o + 0x2968, o + 0x2930);
    Wr<float>(o + 0x2AC8, 1.0f);
    Wr<std::uint64_t>(o + 0x2930, kQuestAcceptCmd);
    Wr<std::uint8_t>(o + 0x2298, 0xC9);
    Wr<std::uint32_t>(o + 0x1D04, 2);
    g_armedAcceptObj.store(o, std::memory_order_release);
    c->rax = kQuestAcceptCmd;
}

// ---------------------------------------------------------------------------
//  安装
// ---------------------------------------------------------------------------
bool BytesAre(std::uintptr_t a, const char* hex)
{
    std::uint8_t want[32];
    std::size_t n = 0;
    for (const char* p = hex; *p && n < sizeof(want);) {
        if (*p == ' ') { ++p; continue; }
        if (!p[1]) return false;
        want[n++] = (std::uint8_t)std::strtoul(std::string(p, 2).c_str(), nullptr, 16);
        p += 2;
    }
    return Readable(a, n) && std::memcmp(reinterpret_cast<const void*>(a), want, n) == 0;
}

std::string Hex(std::uintptr_t a, std::size_t n)
{
    if (!Readable(a, n)) return i18n::Tr("(读不到)", "(unreadable)", "(読めません)");
    std::string s;
    char b[4];
    for (std::size_t i = 0; i < n; ++i) {
        std::snprintf(b, sizeof(b), "%02X ", reinterpret_cast<const std::uint8_t*>(a)[i]);
        s += b;
    }
    return s;
}

template <class T> bool PatchValue(std::uintptr_t a, T expect, T to, const char* what, std::string& rep)
{
    T cur{};
    std::memcpy(&cur, reinterpret_cast<const void*>(a), sizeof(T));
    if (std::memcmp(&cur, &expect, sizeof(T)) != 0) {
        Log("skip %s: 当前值不是原值（%s）", what, Hex(a, sizeof(T)).c_str());
        rep += std::string("·") + what + "没改（被改过或版本不同）\n";
        return false;
    }
    hook::WriteMem(a, &to, sizeof(T));
    Log("patched %s", what);
    return true;
}

} // namespace

bool Ready() { return g_ready; }
bool Enabled() { return g_enabled.load(std::memory_order_acquire); }

int TakeEnteredQuest() { return g_enteredQuest.exchange(0); }

bool Install(const Config& cfg, std::string& report)
{
    report.clear();
    std::uintptr_t tb = 0;
    std::size_t tl = 0;
    if (!hook::TextRange(EXE, tb, tl)) { report = "读不到游戏的代码段"; return false; }

    // 趁游戏刚启动、±2GB 地址空间还干净时先抢占 16KB 近端 arena，避免等 1.5s 后被游戏堆/CoreCLR 挤满。
    if (!hook::InitArena(tb, tb + tl)) { report = "在游戏模块附近要不到内存"; return false; }
    Log("arena = %p", (void*)hook::ArenaBase());

    // Steam 的壳要等游戏自己把代码解开。等到固定点位的原始字节出现（最多 3 分钟）。
    struct Fixed { std::uintptr_t at; const char* bytes; const char* name; };
    const Fixed fixed[] = {
        {kBaseLoad,   "E8 2C 71 7A FF", "BaseLoad"},
        {kBaseLoad2,  "E8 3B A2 F5 FF", "BaseLoad2"},
        {kQuickLoad,  "E8 B6 DA FF FF", "QuickLoad"},
        {kMantleLoad, "40 53 48 83 EC 40 48 8B D9 E8 82 9D", "MantleLoad"},
    };
    const ULONGLONG t0 = ::GetTickCount64();
    for (;;) {
        int ok = 0;
        for (const auto& f : fixed) ok += BytesAre(f.at, f.bytes);
        if (ok > 0) break;
        if (::GetTickCount64() - t0 > 180000) break;
        ::Sleep(200);
    }
    ::Sleep(1500);   // 让同时启动的别的模组先打完它们的补丁，再看现场
    Log("代码段就绪（等了 %llu ms）", (unsigned long long)(::GetTickCount64() - t0));

    bool core = true;
    auto need = [&](bool ok, const char* name, const std::string& why) {
        if (ok) { Log("hooked %s", name); return; }
        core = false;
        Log("FAILED %s: %s", name, why.c_str());
        report += std::string("·") + name + "：" + why + "\n";
    };

    // 特征码：必须恰好一处
    const auto h1 = hook::FindAll(tb, tl, kAobApplyResetAndEquip);
    const auto h2 = hook::FindAll(tb, tl, kAobQuestLoad);
    Log("AOB ApplyResetAndEquip: %zu 处%s", h1.size(), h1.size() == 1 ? "" : "（必须恰好 1 处）");
    Log("AOB QuestLoad: %zu 处", h2.size());

    // 固定点位
    bool fixedOk[4];
    for (int i = 0; i < 4; ++i) {
        fixedOk[i] = BytesAre(fixed[i].at, fixed[i].bytes);
        if (!fixedOk[i]) Log("%s 现场字节不对：%s", fixed[i].name, Hex(fixed[i].at, 12).c_str());
    }

    // 核心钩子要么全装，要么一个都不装 —— 装一半比不装更糟（会卡在重置中）
    if (h1.size() == 1 && h2.size() == 1 && fixedOk[0] && fixedOk[1] && fixedOk[2]) {
        static const std::uint8_t d1[] = {0x48, 0x8B, 0xCB, 0xFF, 0x50, 0x70};
        static const std::uint8_t d2[] = {0xF7, 0x81, 0x98, 0x22, 0x00, 0x00, 0x11, 0x00, 0x00, 0x80};
        need(hook::InstallCtxHook(h1[0], 6, OnApplyResetAndEquip, d1, sizeof(d1)), "ApplyResetAndEquip", "装钩子失败");
        need(hook::InstallCtxHook(h2[0], 10, OnQuestLoad, d2, sizeof(d2)), "QuestLoad", "装钩子失败");
        need(hook::InstallCallGate(kBaseLoad, &g.restart, 2, -1, &g_gateEnabled, &g_gateInflight),
             "BaseLoad", "装钩子失败");
        need(hook::InstallCallGate(kBaseLoad2, &g.restart, 2, 3, &g_gateEnabled, &g_gateInflight),
             "BaseLoad2", "装钩子失败");
        need(hook::InstallCallGate(kQuickLoad, &g.restart, 2, -1, &g_gateEnabled, &g_gateInflight),
             "QuickLoad", "装钩子失败");
    } else {
        core = false;
        report += "·重开用到的代码和预期对不上：游戏版本不同，或者被别的模组改过"
                  "（同时开着 IN-Q.exe 也会这样）\n";
        if (h1.size() != 1) report += "  ApplyResetAndEquip 特征码找到 " + std::to_string(h1.size()) + " 处\n";
        if (h2.size() != 1) report += "  QuestLoad 特征码找到 " + std::to_string(h2.size()) + " 处\n";
        for (int i = 0; i < 3; ++i)
            if (!fixedOk[i]) report += std::string("  ") + fixed[i].name + " 被改过\n";
    }

    // 核心钩子失败时不打任何非核心补丁，保持游戏代码干净。
    if (core) {
        // 黑龙开局脱衣装的修复：函数开头，rsi==0 时直接返回。这是修 bug，一直开着
        if (fixedOk[3]) {
            hook::Emitter e;
            e.b({0x48, 0x85, 0xF6, 0x75, 0x01, 0xC3})       // test rsi,rsi ; jnz +1 ; ret
             .b({0x40, 0x53, 0x48, 0x83, 0xEC, 0x40})       // push rbx ; sub rsp,40
             .jmpAbs(kMantleLoad + 6);
            const std::uintptr_t s = hook::Commit(e);
            if (s && hook::PatchJump(kMantleLoad, 6, s)) Log("hooked MantleLoad");
            else report += "·衣装修复没装上\n";
        } else {
            report += "·衣装修复没装（那里被别的模组改过，比如 MantleRemover）\n";
        }

        // 缩短转场黑屏 / 快速重置
        PatchValue<std::uint32_t>(kQuickReset, 4, 5, "快速重置", report);
        // 道具套装：读屏障可随开关立即装卸（不重启游戏）。初始状态跟随配置，
        // 运行中由 main 在设置变化时调用 SetItemBarrier。
        SetItemBarrier(cfg.itemAutoApply);
        if (cfg.quickBlackout) {
            PatchValue<float>(kBlackOut1, 1.4f, 0.1f, "转场黑屏1", report);
            PatchValue<float>(kBlackOut2, 0.5f, 0.1f, "转场黑屏2", report);
        }

        // Original speedrun_util identifies this as uGUIQuestPrepare::depart.
        // Intercept before its first instruction, while the hub UI is still alive.
        const auto depart = hook::FindAll(tb, tl,
            "48 89 5C 24 20 55 48 83 EC 40 48 8B E9 C6 81 84 2B 00 00 00");
        static const std::uint8_t departHead[] = {0x48,0x89,0x5C,0x24,0x20};
        if (depart.size()!=1 || !hook::InstallCtxHook(depart[0],5,OnItemDeparture,departHead,sizeof(departHead))) {
            report += "Departure item hook unavailable; departure auto-apply disabled.\n";
            Log("item departure: hook unavailable (%zu matches)",depart.size());
        } else Log("item departure: pre-depart hook installed");
    }
    // Sealed by main after audio_fix also commits its stubs into the shared arena.
    ApplyOptions(cfg);
    g_ready = core;
    return core;
}

// 面板上「现在到底是哪份」按这套算：套装自己指定了就用套装的，否则用全局的。
// 界面和实际写入都用这个，避免出现「显示的是 A，吃进去的是 B」。
void ApplyOptions(const Config& cfg, bool resetFood)
{
    // 禁用先关总闸并排空回调；启用则在所有选项发布完整之后最后开闸。
    if (!cfg.enabled) SetEnabled(false);
    g_palicoEnabled.store(cfg.palicoEnabled, std::memory_order_release);
    if (!cfg.palicoEnabled) g.palicoLoadout = 0;
    g_departureItemsEnabled.store(cfg.itemAutoApply && cfg.enabled, std::memory_order_release);
    g.optReset = cfg.reset ? 1 : 0;
    g.optAcceptOnly = cfg.acceptOnly ? 1 : 0;
    g.optWyvern = cfg.wyvern ? 1 : 0;
    g.questId = (std::uint32_t)cfg.questId;   // 0 = 用上一次的任务（QuestLoad 里会去读）
    const bool safeEquip = SafeImmediateEquip();
    const bool manualFoodChange = resetFood || !g_haveFoodOption || cfg.food != g_lastFoodOption;
    // reqSave calls ApplyOptions after an active-set selection. In a quest it
    // must not silently replace the effective meal with the new set's meal.
    // A deliberate change to the global meal is independent and remains valid.
    if (safeEquip || manualFoodChange) g.food = cfg.food;
    g_haveFoodOption = true;
    g_lastFoodOption = cfg.food;
    if (const LoadoutSet* s = cfg.FindSetById(cfg.activeSet)) {
        if (safeEquip && s->food > 0) g.food = s->food;
        if (gamedata::ValidQuestId(s->quest)) g.questId = (std::uint32_t)s->quest;
    }
    if (cfg.enabled) SetEnabled(true);
}

// ---------------------------------------------------------------------------
//  套装名字 → 编号
//
//  装备套装：每格 0x2B0，第 n 格的武器字段在 存档+10CCF4+(n-1)*2B0（CT 用它判空）。
//  名字字段的位置 CT 没用到，先按「256 字节名字紧挨在武器字段前面」找，
//  找不到再在整张表里搜一遍，把实际位置写进日志 —— 第一次实机跑完就能定下来。
// ---------------------------------------------------------------------------
namespace {
bool IsNumber(const std::string& s, int& v)
{
    if (s.empty()) return false;
    for (char ch : s) if (ch < '0' || ch > '9') return false;
    v = std::atoi(s.c_str());
    return true;
}

} // namespace

// 配置里存的就是编号：装备是「游戏里第几套」（1..224），道具是 "#存放格" 或显示编号。
// 不是编号的一律当没配 —— 旧格式（0.7.1 及以前按名字存）不再解析。
int ResolveEquip(const std::string& s)
{
    int v = 0;
    if (IsNumber(s, v)) return (v >= 1 && v <= 224) ? v : 0;
    if (!s.empty()) Log("equip '%s' 不是编号，忽略（旧配置不再按名字解析）", s.c_str());
    return 0;
}

// ---------------------------------------------------------------------------
//  道具套装有两套编号（实机确认）：
//    存放格 s（1..80）：数据在存档里的位置。名字在 存档 + s*768 - 28，
//                       CT 的「是否有效」字段在 存档 + s*768 + 278。
//    显示编号 d（1..80）：游戏列表里看到的顺序，玩家排过序就和存放格不一样。
//                       套用命令要的是显示编号。
//  两者由 存档+37FF8 的 80 字节表连起来：表[d-1] = s-1。
//  老 IN-Q 把按名字查到的存放格直接当显示编号用，排过序的人就会套错（用户实测：
//  选「米拉2」（存放 5 / 显示 20）结果套上了显示第 5 号「重弩」）。
// ---------------------------------------------------------------------------
std::uintptr_t ItemNameAt(std::uintptr_t slot, int s) { return slot + std::uintptr_t(s) * 0x768 - 0x28; }

// 道具袋与道具套装的条目布局（实机核对）：每格 0x10，前 8 字节是物品数据指针，
// +8 是物品 id，+0xC 是数量。道具袋在存档槽 +0x38080；套装记录在 slot+n*0x768，
// 24 格从记录 -0x08 开始，所以第 i 格的 id/count 就是记录 + i*0x10 处的 +0/+4。
constexpr std::uintptr_t kPouch = 0x38080;
struct ItemCell { std::uint32_t id; std::uint32_t count; };

bool ReadLoadoutCells(std::uintptr_t slot, int store, ItemCell (&cells)[24])
{
    if (store < 1 || store > 80) return false;
    const std::uintptr_t rec = slot + std::uintptr_t(store) * 0x768;
    if (!Readable(rec, 24 * 0x10)) return false;
    for (int i = 0; i < 24; ++i) {
        cells[i].id = Rd<std::uint32_t>(rec + std::uintptr_t(i) * 0x10);
        cells[i].count = Rd<std::uint32_t>(rec + std::uintptr_t(i) * 0x10 + 4);
    }
    return true;
}

constexpr std::uintptr_t kItemOrder = 0x37FF8;

// 读顺序表；不是 0..79 的排列就当没排过序（显示编号 = 存放格）。
// 仅当 slot+kItemOrder 内存本身不可读时返回 false 且设置 readable=false。
bool ItemOrder(std::uintptr_t slot, std::uint8_t order[80], bool* readable = nullptr)
{
    for (int j = 0; j < 80; ++j) order[j] = (std::uint8_t)j;
    if (!Readable(slot + kItemOrder, 80)) {
        if (readable) *readable = false;
        return false;
    }
    if (readable) *readable = true;
    std::memcpy(order, reinterpret_cast<const void*>(slot + kItemOrder), 80);
    bool seen[80] = {};
    for (int i = 0; i < 80; ++i) {
        if (order[i] >= 80 || seen[order[i]]) {
            for (int j = 0; j < 80; ++j) order[j] = (std::uint8_t)j;
            Log("道具套装顺序表不是排列，按未排序处理");
            return false;
        }
        seen[order[i]] = true;
    }
    return true;
}

int ItemStoreOfDisplay(std::uintptr_t slot, int d)
{
    if (d < 1 || d > 80 || !slot) return 0;
    std::uint8_t order[80];
    bool readable = false;
    ItemOrder(slot, order, &readable);
    if (!readable) return 0;
    return order[d - 1] + 1;
}

// 返回显示编号（套用命令要的就是它）。"#存放格" 是按玩家排过序也不会错的写法；
// 数字按游戏里看到的编号理解；名字先找存放格再换算。
int ResolveItem(const std::string& s)
{
    int v = 0;
    if (!s.empty() && s[0] == '#') {
        const int st = std::atoi(s.c_str() + 1);
        const std::uintptr_t slot = SaveSlot();
        if (st < 1 || st > 80 || !slot) return 0;
        std::uint8_t order[80];
        bool readable = false;
        ItemOrder(slot, order, &readable);
        if (!readable) return 0;
        for (int d = 1; d <= 80; ++d) {
            if (order[d - 1] + 1 == st) return d;
        }
        return 0;
    }
    if (IsNumber(s, v)) return (v >= 1 && v <= 80) ? v : 0;
    Log("item '%s' 不是编号，忽略（旧配置不再按名字解析）", s.c_str());
    return 0;
}

// ---------------------------------------------------------------------------
//  快捷键
// ---------------------------------------------------------------------------
namespace {
int g_pendingSetItem = 0;
bool g_explicitHubItem = false;
bool g_immediateSetItem = false; // worker-owned; distinguishes restart QueueSet
std::uint32_t g_immediateItemStage = 0;

bool ItemSelectionContext(std::uint32_t& stage)
{
    const auto q = P(pQuest);
    if (!q || !Readable(q + 0x38, 4)) return false;
    stage = Rd<std::uint32_t>(q + 0x38);
    const auto ui = Ui();
    const auto load = ui ? P(ui + 0x20) : 0;
    return (stage == 2 || stage == 0xD) && load &&
           Readable(load + 0x1D04, 4) && Rd<std::uint32_t>(load + 0x1D04) == 0;
}
bool g_pendingLink = false;
bool g_hasPendingLink = false;

// Only a positively observed hub can arm one quest-entry apply. Loading in
// the same quest never arms another one, even after ResetOnly clears restart.
struct ItemEntryTracker {
    std::uintptr_t slot = 0;
    bool armed = false;
    int stableStage = 0;
    std::uint64_t since = 0;
    void Reset() { *this = {}; }
    void BeginReset(bool fromHub, std::uintptr_t currentSlot) {
        Reset(); slot = currentSlot; armed = fromHub && currentSlot != 0;
    }
    bool Observe(int stage, bool idle, bool restarting, std::uintptr_t currentSlot, std::uint64_t now) {
        if (!currentSlot || currentSlot != slot) { Reset(); slot = currentSlot; }
        if (!currentSlot || !idle || restarting || (stage != 1 && stage != 2 && stage != 0xD)) {
            stableStage = 0; since = now; return false;
        }
        if (stableStage != stage) { stableStage = stage; since = now; return false; }
        if (now - since < 500) return false;
        if (stage == 1) { armed = true; return false; }
        if (!armed) return false;
        armed = false;
        return true;
    }
};
ItemEntryTracker g_itemEntry;

// 局内套用道具套装后补回被消耗的数量：套装记录里的数量是「满」的参考值。
// 只对当前袋里 id 已经变成该套装的格子补，绝不动别的格子。
struct RefillPlan { std::uintptr_t slot = 0; int store = 0; std::uint64_t deadline = 0; bool fillEmpty = false; bool requireAll = false; };
RefillPlan g_refillPlan;
std::atomic<bool> g_refillRequest{false};

void ServiceItemRefill(std::uintptr_t slot, std::uint64_t now)
{
    if (!g_refillPlan.store) return;
    if (slot != g_refillPlan.slot || now > g_refillPlan.deadline) { g_refillPlan = {}; return; }
    ItemCell cells[24];
    if (!ReadLoadoutCells(slot, g_refillPlan.store, cells)) return;
    if (g_refillPlan.fillEmpty) {
        // 手动补全 / 自己接任务、救援：既然选中了这套道具套装，就直接把整袋
        // 设成这套的配置（包括清掉这套没带的格子），不跟当前袋里有什么较劲。
        int changed = 0;
        for (int i = 0; i < 24; ++i) {
            const std::uintptr_t at = slot + kPouch + std::uintptr_t(i) * 0x10;
            if (Rd<std::uint32_t>(at + 8) == cells[i].id && Rd<std::uint32_t>(at + 0xC) == cells[i].count)
                continue;
            Wr<std::uint32_t>(at + 8, cells[i].id);
            Wr<std::uint32_t>(at + 0xC, cells[i].count);
            ++changed;
        }
        if (changed) Log("item refill: 套装 %d 覆盖 %d 格", g_refillPlan.store, changed);
        g_refillPlan = {};
        return;
    }
    // 套用后的自动补全：等游戏把这套的每件道具都装进袋里（位置不论），再补数量。
    std::uint32_t bagId[24] = {}, bagCount[24] = {};
    for (int i = 0; i < 24; ++i) {
        bagId[i] = Rd<std::uint32_t>(slot + kPouch + std::uintptr_t(i) * 0x10 + 8);
        bagCount[i] = Rd<std::uint32_t>(slot + kPouch + std::uintptr_t(i) * 0x10 + 0xC);
    }
    auto findBag = [&](std::uint32_t id) {
        for (int i = 0; i < 24; ++i) if (bagId[i] == id) return i;
        return -1;
    };
    if (g_refillPlan.requireAll) {
        for (int i = 0; i < 24; ++i) {
            if (!cells[i].id) continue;
            if (findBag(cells[i].id) < 0) return;
        }
    }
    int changed = 0;
    for (int i = 0; i < 24; ++i) {
        if (!cells[i].id || !cells[i].count) continue;
        const int at = findBag(cells[i].id);
        if (at < 0) continue;   // 自动补全不凭空塞新的道具种类
        if (bagCount[at] < cells[i].count) {
            Wr<std::uint32_t>(slot + kPouch + std::uintptr_t(at) * 0x10 + 0xC, cells[i].count);
            bagCount[at] = cells[i].count;
            ++changed;
        }
    }
    if (changed) Log("item refill: 套装 %d 补回 %d 格数量", g_refillPlan.store, changed);
    g_refillPlan = {};
}

int g_savedRadial = -1;                 // CT 的 wassetting：套道具前「联动快捷栏」原来的值
std::uintptr_t g_savedRadialSlot = 0;    // 必须恢复到当时改过的同一个存档槽
RestartWatchdog g_restartWatchdog;       // 主循环拥有；新请求/取消/停用都重置

// Control operations (Tick/requests/enable/cancel) are serialized by the main
// loop's existing Model lock. Hooks must never call these draining operations.
void OpenEntrances()
{
    ::InterlockedExchange(reinterpret_cast<volatile LONG*>(&g_gateEnabled), 1);
    g_enabled.store(true, std::memory_order_seq_cst);
}

void RestoreRadial()
{
    if (g_savedRadial == -1) return;
    if (g_savedRadialSlot)
        Wr<std::uint8_t>(g_savedRadialSlot + 0x140415, (std::uint8_t)g_savedRadial);
    g_savedRadial = -1;
    g_savedRadialSlot = 0;
}

void CloseAndDrain()
{
    ::InterlockedExchange(reinterpret_cast<volatile LONG*>(&g_gateEnabled), 0);
    g_enabled.store(false, std::memory_order_seq_cst);
    // Never call with a live ActiveCall (in particular, not from Tick's work
    // scope). Drain before clearing restart: an admitted callback/gate can
    // still publish a later stage until its inflight count reaches zero.
    while (g_inflight.load(std::memory_order_seq_cst) != 0 ||
           ::InterlockedCompareExchange(reinterpret_cast<volatile LONG*>(&g_gateInflight), 0, 0) != 0)
        ::Sleep(0);
}

RestartWatchdog::Loading ReadLoading()
{
    const std::uintptr_t ui = Ui();
    const std::uintptr_t load = ui ? P(ui + 0x20) : 0;
    if (!load || !Readable(load + 0x1D04, sizeof(std::uint32_t)))
        return RestartWatchdog::Loading::Unknown;
    return Rd<std::uint32_t>(load + 0x1D04) != 0
        ? RestartWatchdog::Loading::Busy : RestartWatchdog::Loading::Idle;
}

void ClearPendingAfterDrain()
{
    // Called only after both entrances are closed and all writers have drained.
    g_restartWatchdog.Reset();
    ::InterlockedExchange(reinterpret_cast<volatile LONG*>(&g.restart), 0);
    g.optResetOnly = 0;
    g.equipLoadout = 0;
    g.palicoLoadout = 0;
    g.itemLoadout = 0;
    g_pendingEquipApply.store(0, std::memory_order_release);
    g_externalAllowInQuest.store(false, std::memory_order_release);
    g_pendingSetItem = 0; g_explicitHubItem = false;
    g_immediateSetItem = false;
    g_refillPlan = {};
    g_refillRequest.store(false, std::memory_order_release);
    g_itemEntry.Reset();
    g_restartItemFromHub.store(false, std::memory_order_release);
    g_restartDepartureItem.store(0, std::memory_order_release);
    g_restartDepartureSlot.store(0, std::memory_order_release);
    g_departureItem.store(0, std::memory_order_release);
    g_departureSlot.store(0, std::memory_order_release);
    g_deferredUnsafeEquipWarning.store(false, std::memory_order_release);
    g_pendingHubReturn.store(false, std::memory_order_release);
    g_pendingLink = false;
    g_hasPendingLink = false;
    g.message = 0;
    g_guiAnchorAnim = 0;
    g_guiAnchorSeenMs = 0;
    g_enteredQuest.exchange(0, std::memory_order_acq_rel);
}
} // namespace

void CancelPending()
{
    const bool wasEnabled = Enabled();
    SetEnabled(false);
    // Cancellation must not resnapshot the entered-quest baseline or reapply
    // options: retain the user's current effective quest/food/reset settings.
    if (wasEnabled) OpenEntrances();
}

void SetEnabled(bool enabled)
{
    if (enabled) {
        if (g_enabled.load(std::memory_order_acquire)) return;
        // 卸载期间发生的任务变化不应在重新装载时倒灌进配置；以当前值作为新基线。
        const std::uintptr_t ui = game::Ui();
        const std::uintptr_t last = ui ? game::P(ui + 0x3B8) : 0;
        const int entered = last ? (int)game::Rd<std::uint32_t>(last + 0x2B94) : 0;
        g_enteredSeen = gamedata::ValidQuestId(entered) ? entered : 0;
        g_enteredQuest.store(0, std::memory_order_release);
        g_restartWatchdog.Reset();
        OpenEntrances();
        return;
    }
    CloseAndDrain();
    // 套道具时临时改过的快捷栏也在发布 Dormant 前恢复，并绑定原存档槽。
    RestoreRadial();
    ClearPendingAfterDrain();
}

// 把一套全套里的装备/道具/猫饭/任务排进待办。装备由 ApplyResetAndEquip 钩子在游戏线程里换，
// 道具由下一次 Tick 发 UI 命令，猫饭在下次读盘时写。
void QueueSet(const LoadoutSet& s)
{
    if (g_immediateSetItem) {
        g_pendingSetItem = 0; g_explicitHubItem = false;
        g_hasPendingLink = false;
        g_immediateSetItem = false;
    }
    const int e = ResolveEquip(s.equip);
    const int it = ResolveItem(s.item);
    if (!s.equip.empty() && !e) ChatOnce(ChatNotice::MissingEquip, i18n::Fmt(i18n::Tr("Better-IN-Q：装备套装「%s」找不到（旧版按名字存的请在套装页重选）",
                                                       "Better-IN-Q: loadout \"%s\" not found (old name-based configs need re-picking)",
                                                       "Better-IN-Q：装備セット「%s」が見つかりません（旧形式の設定は選び直してください）"), s.equip.c_str()));
    if (!s.item.empty() && !it) ChatOnce(ChatNotice::MissingItem, i18n::Fmt(i18n::Tr("Better-IN-Q：道具套装「%s」找不到（旧版按名字存的请在套装页重选）",
                                                       "Better-IN-Q: item loadout \"%s\" not found (old name-based configs need re-picking)",
                                                       "Better-IN-Q：アイテムセット「%s」が見つかりません（旧形式の設定は選び直してください）"), s.item.c_str()));
    if (e) g.equipLoadout = e;
    if (it) { g_pendingSetItem = it; g_pendingLink = s.linkRadial; g_hasPendingLink = true; }
    if (s.food > 0) g.food = s.food;
    g.palicoLoadout = g_palicoEnabled.load(std::memory_order_acquire) &&
        s.palicoLoadout > 0 && s.palicoLoadout <= 24 ? s.palicoLoadout : 0;
    if (gamedata::ValidQuestId(s.quest)) g.questId = (std::uint32_t)s.quest;
}

bool RequestEquipApply(const Config& cfg, const std::string& equip)
{
    // 和 SetEnabled(false) 共用 inflight 闸门：停用会等发布者退出后再清队列，
    // 不会出现检查 Enabled 后恰好进入 Dormant、随后又发布旧请求的竞态。
    ActiveCall call;
    if (!call || !cfg.enabled || !g_ready) return false;
    const int n = equip.empty() ? 0 : ResolveEquip(equip);
    if (n && !SafeImmediateEquip()) {
        g_pendingEquipApply.store(0, std::memory_order_release);
        g_externalAllowInQuest.store(false, std::memory_order_release);
        WarnUnsafeEquipOnce();
        return false;
    }
    g_externalAllowInQuest.store(false, std::memory_order_release);
    g_pendingEquipApply.store(n, std::memory_order_release);
    return equip.empty() || n != 0;
}

bool RequestActiveSetEquipApply(const Config& cfg)
{
    ActiveCall call;
    if (!call || !cfg.enabled || !g_ready) return false;
    if (g.restart != 0) return false; // never overwrite the intentional restart queue
    if (g_immediateSetItem) {
        g_pendingSetItem = 0; g_explicitHubItem = false;
        g_hasPendingLink = false;
        g_immediateSetItem = false;
    }
    const LoadoutSet* s = cfg.activeSet > 0 ? cfg.FindSetById(cfg.activeSet) : nullptr;
    g_explicitHubItem = false;
    if (!s) return RequestEquipApply(cfg, std::string());
    if (SafeImmediateEquip()) {
        const bool equipOk = RequestEquipApply(cfg, s->equip);
        const int item = s->item.empty() ? 0 : ResolveItem(s->item);
        if (item && !EnsureItemCommand()) {
            Log("item selection: BIQ callable unavailable; item request rejected");
            return false;
        }
        g_pendingSetItem = item;
        g_immediateSetItem = item != 0;
        g_immediateItemStage = 1;
        g_explicitHubItem = item != 0;
        g_pendingLink = s->linkRadial;
        g_hasPendingLink = item != 0;
        return equipOk && (s->item.empty() || item != 0);
    }
    // Deliberate restart QueueSet is a different path: never alter its queued
    // equipment here. Ordinary active-set selection in the field is item-only.
    g_pendingEquipApply.store(0, std::memory_order_release);
    g_externalAllowInQuest.store(false, std::memory_order_release);
    WarnUnsafeEquipOnce();
    if (!ItemSelectionContext(g_immediateItemStage)) return false;
    const int item = s->item.empty() ? 0 : ResolveItem(s->item);
    g_pendingSetItem = item;
    g_immediateSetItem = item != 0;
    g_pendingLink = s->linkRadial;
    g_hasPendingLink = item != 0;
    return s->item.empty() || item != 0;
}

LiveContext QueryLiveContext()
{
    LiveContext ctx;
    ctx.restartStage = g.restart;
    ctx.enteredQuest = g_enteredSeen;
    const std::uintptr_t q = P(pQuest);
    if (q && Readable(q + 0x38, 4)) {
        ctx.stage = Rd<std::uint32_t>(q + 0x38);
    }
    const std::uintptr_t ui = Ui();
    const std::uintptr_t load = ui ? P(ui + 0x20) : 0;
    if (load && Readable(load + 0x1D04, 4)) {
        ctx.loading = Rd<std::uint32_t>(load + 0x1D04) != 0 ? 1 : 0;
    }
    return ctx;
}

bool RequestExplicitLoadout(const Config& cfg,
                            int equip,
                            int itemDisplay,
                            bool hasLinkRadial,
                            bool linkRadial,
                            int food,
                            bool allowInQuest)
{
    ActiveCall call;
    if (!call || !cfg.enabled || !g_ready || g.restart != 0) return false;
    if (equip < 0 || equip > 224 || itemDisplay < 0 || itemDisplay > 80) return false;
    if (food > 0 && !cfg.foods.count(food)) return false;

    // 先完成全部校验，确保失败时零副作用（绝不提前提交装备或猫饭）。
    const std::uintptr_t slot = (equip > 0 || itemDisplay > 0) ? SaveSlot() : 0;
    if (equip > 0) {
        if (!allowInQuest && !SafeImmediateEquip()) {
            return false;
        }
        if (!slot || !Readable(slot + std::uintptr_t(equip - 1) * 0x2B0 + 0x10CCF4, 4) ||
            Rd<std::uint32_t>(slot + std::uintptr_t(equip - 1) * 0x2B0 + 0x10CCF4) == 0xFFFFFFFF) {
            return false;
        }
    }
    if (itemDisplay > 0) {
        const int st = slot ? ItemStoreOfDisplay(slot, itemDisplay) : 0;
        if (!slot || !st || !Readable(slot + std::uintptr_t(st) * 0x768 + 0x278, 4) ||
            Rd<std::uint32_t>(slot + std::uintptr_t(st) * 0x768 + 0x278) == 0) {
            return false;
        }
    }

    if (equip > 0) {
        g_externalAllowInQuest.store(allowInQuest, std::memory_order_release);
        g_pendingEquipApply.store(equip, std::memory_order_release);
    }
    if (food == -1 || food > 0) {
        g.food = food;
    }
    if (itemDisplay > 0) {
        g_pendingSetItem = itemDisplay;
        g_immediateSetItem = false;
        g_explicitHubItem = false;
        g_hasPendingLink = hasLinkRadial;
        g_pendingLink = linkRadial;
    }
    return true;
}

bool QueueLoadoutSetById(const Config& cfg, int setId)
{
    ActiveCall call;
    if (!call || !cfg.enabled || !g_ready || g.restart != 0 || setId <= 0) return false;
    const LoadoutSet* s = cfg.FindSetById(setId);
    if (!s) return false;
    QueueSet(*s);
    return true;
}

void RequestRestart(const Config& cfg)
{
    ActiveCall call;
    if (!call || !cfg.enabled) return;
    if (!g_ready) {
        ChatOnce(ChatNotice::CoreUnavailable, i18n::Tr("Better-IN-Q：重开功能没装上，详情见 BetterINQ.log",
                      "Better-IN-Q: the restart hook did not install, see BetterINQ.log",
                      "Better-IN-Q：再開機能を組み込めませんでした。BetterINQ.log を見てください"));
        return;
    }
    if (g.restart != 0) return;
    if (IsNetworkErrorWindowOpenOrQueued()) { LogResetDiag("req_restart_modal"); Chat(NetworkErrorCancelText()); return; }
    // 重开将按当前 Active 配置排队，不能在重开完后再补套旧的面板选择。
    g_pendingEquipApply.store(0, std::memory_order_release);
    g_externalAllowInQuest.store(false, std::memory_order_release);
    if (cfg.activeSet > 0) {
        if (const LoadoutSet* s = cfg.FindSetById(cfg.activeSet)) QueueSet(*s);
        else ChatOnce(ChatNotice::MissingActiveSet, i18n::Fmt(i18n::Tr("Better-IN-Q：配置里没有编号 %d 的全套",
                                     "Better-IN-Q: no loadout #%d in the config",
                                     "Better-IN-Q：設定にセット番号 %d がありません"), cfg.activeSet));
    }
    // Do not queue a GUI item command alongside reset/departure. Hub-origin
    // restarts apply immediately before BIQ departure; field-origin restarts never do.
    const bool fromHub = SafeImmediateEquip();
    const auto originSlot = SaveSlot();
    const auto selected = cfg.FindSetById(cfg.activeSet);
    g_restartItemFromHub.store(fromHub, std::memory_order_release);
    g_restartDepartureSlot.store(originSlot, std::memory_order_release);
    g_restartDepartureItem.store(selected ? ResolveItem(selected->item) : 0, std::memory_order_release);
    g_itemEntry.BeginReset(fromHub, originSlot);
    g_pendingSetItem = 0; g_explicitHubItem = false; g_immediateSetItem = false; g_hasPendingLink = false;
    g_refillPlan = {}; g_refillRequest.store(false, std::memory_order_release);
    g_pendingHubReturn.store(false, std::memory_order_release);
    g_restartWatchdog.Reset();
    g.restart = 1;
    LogResetDiag("req_restart_armed");
}

// 只重置（原 IN-Q 的 Reset only，CT 里是 [Restart+6]）：把当前任务重置掉、回据点，
// 不接任务也不出发。不套用全套配置 —— 这一趟只是把任务清掉。
void RequestResetOnly()
{
    ActiveCall call;
    if (!call) return;
    if (!g_ready) {
        ChatOnce(ChatNotice::CoreUnavailable, i18n::Tr("Better-IN-Q：重开功能没装上，详情见 BetterINQ.log",
                      "Better-IN-Q: the restart hook did not install, see BetterINQ.log",
                      "Better-IN-Q：再開機能を組み込めませんでした。BetterINQ.log を見てください"));
        return;
    }
    if (g.restart != 0) return;
    if (IsNetworkErrorWindowOpenOrQueued()) { LogResetDiag("req_resetonly_modal"); Chat(NetworkErrorCancelText()); return; }
    g_restartItemFromHub.store(false, std::memory_order_release);
    g_restartDepartureItem.store(0, std::memory_order_release);
    g_itemEntry.BeginReset(false, SaveSlot());
    g_pendingSetItem = 0; g_explicitHubItem = false; g_immediateSetItem = false; g_hasPendingLink = false;
    g_refillPlan = {}; g_refillRequest.store(false, std::memory_order_release);
    g_pendingHubReturn.store(false, std::memory_order_release);
    g.optResetOnly = 1;
    g_restartWatchdog.Reset();
    g.restart = 1;
    LogResetDiag("req_resetonly_armed");
}

bool RequestPouchRefill(const Config& cfg, bool ignoreHotkeyGate)
{
    ActiveCall call;
    if (!call || !cfg.enabled || (!ignoreHotkeyGate && !cfg.refillHotkey) || !g_ready) return false;
    g_refillRequest.store(true, std::memory_order_release);
    return true;
}

namespace {
std::mutex g_itemCmdMx;
bool EnsureItemCommand()
{
    if (!g_ready) return false;
    std::lock_guard<std::mutex> lk(g_itemCmdMx);
    // No executable patching. Verify the original command ABI before publishing
    // a private copy of its six-entry callable vtable.
    const std::uintptr_t table = kItemLoadoutCmd;
    const std::uint8_t applyHead[] = {0x48,0x89,0x5C,0x24,0x08,0x48,0x89,0x74,0x24,0x10};
    if (!Readable(table, sizeof(g_itemCommandTable)) ||
        Rd<std::uintptr_t>(table) != EXE + 0x1D37230 ||
        Rd<std::uintptr_t>(table + 8) != EXE + 0x1D37230 ||
        Rd<std::uintptr_t>(table + 0x10) != EXE + 0x1D37CC0 ||
        !Readable(EXE + 0x1D38110, sizeof(applyHead)) ||
        std::memcmp(reinterpret_cast<const void*>(EXE + 0x1D38110), applyHead, sizeof(applyHead))) {
        Log("item command: original callable/apply contract mismatch; override disabled");
        return false;
    }
    if (!g_itemApply) {
        std::memcpy(g_itemCommandTable, reinterpret_cast<const void*>(table), sizeof(g_itemCommandTable));
        g_itemOriginalInvoke = reinterpret_cast<ItemCommandInvoke>(g_itemCommandTable[2]);
        g_itemCommandTable[0] = g_itemCommandTable[1] = reinterpret_cast<std::uintptr_t>(&CopyItemCommand);
        g_itemCommandTable[2] = reinterpret_cast<std::uintptr_t>(&InvokeItemCommand);
        g_itemApply = reinterpret_cast<ItemApply>(EXE + 0x1D38110);
    }
    return true;
}

} // namespace

namespace {
void ApplyDepartureItems(int display, std::uintptr_t originSlot)
{
    if (!g_departureItemsEnabled.load(std::memory_order_acquire) || !SafeImmediateEquip()) return;
    const auto slot = SaveSlot();
    if (!slot || slot != originSlot || display < 1 || display > 80) return;
    const int store = ItemStoreOfDisplay(slot,display);
    if (!store || !Rd<std::uint32_t>(slot + std::uintptr_t(store)*0x768 + 0x278)) return;
    const auto ui = Ui();
    const auto owner = ui ? P(ui + 0x170) : 0;
    if (!owner || Rd<std::uintptr_t>(owner) != EXE + 0x3460220 || !EnsureItemCommand()) {
        Log("item departure: item GUI/ABI unavailable; skipped before departure");
        return;
    }
    // This is the same native yes/include-radial implementation as BIQ's
    // private callable, not a queued command consumed later during loading.
    g_itemApply(owner,display-1,0);
    Log("item departure: native apply returned for loadout %d before departure",display);
}
void OnRestartItemDeparture()
{
    // Snapshot the origin at the accepted Restart request, not at eventual
    // departure: a field-origin restart may pass through a hub too.
    if (!g_restartItemFromHub.exchange(false, std::memory_order_acq_rel)) return;
    const int display = g_restartDepartureItem.exchange(0, std::memory_order_acq_rel);
    ApplyDepartureItems(display, g_restartDepartureSlot.load(std::memory_order_acquire));
}
void OnItemDeparture(Ctx*)
{
    ActiveCall call;
    if (!call) return;
    if (g.restart != 0) {
        OnRestartItemDeparture();
        return;
    }
    ApplyDepartureItems(g_departureItem.load(std::memory_order_acquire),
                        g_departureSlot.load(std::memory_order_acquire));
}
} // namespace

bool SetItemBarrier(bool on)
{
    g_itemCommandOverride.store(false, std::memory_order_release);
    if (!on) return true;
    if (!EnsureItemCommand()) return false;
    g_itemCommandOverride.store(true, std::memory_order_release);
    Log("item command: BIQ-only direct apply enabled; native setting reads untouched");
    return true;
}

std::vector<NamedLoadout> ListEquipLoadouts()
{
    std::vector<NamedLoadout> r;
    const std::uintptr_t slot = SaveSlot();
    if (!slot) return r;
    for (int n = 1; n <= 224; ++n) {
        const std::uintptr_t w = slot + 0x10CCF4 + std::uintptr_t(n - 1) * 0x2B0;
        if (!Readable(w - 0x100, 0x104) || Rd<std::uint32_t>(w) == 0xFFFFFFFF) continue;   // 空格子
        char name[0x101] = {};
        std::memcpy(name, reinterpret_cast<const void*>(w - 0x100), 0x100);
        r.push_back({n, name[0] ? std::string(name) : std::string(i18n::Tr("装备套装 ", "Equip loadout ", "装備セット ")) + std::to_string(n), n});
    }
    return r;
}

std::vector<NamedLoadout> ListPalicoLoadouts()
{
    std::vector<NamedLoadout> result;
    const std::uintptr_t slot = SaveSlot();
    if (!slot) return result;
    for (int n = 1; n <= 24; ++n) {
        const std::uintptr_t record = slot + 0x13B574 + std::uintptr_t(n - 1) * 0x130;
        // DLL 9e00: +0x100 is the saved weapon, -1 denotes an empty record.
        // Weapon validity defines an occupied record; an empty name is valid.
        if (!Readable(record, 0x104) || Rd<std::uint32_t>(record + 0x100) == 0xFFFFFFFFu) continue;
        char name[65] = {};
        std::memcpy(name, reinterpret_cast<const void*>(record), 64);
        const std::string text(name);
        const bool blank = text.find_first_not_of(" \t\r\n") == std::string::npos;
        result.push_back({n, blank ? std::string(i18n::Tr("随从套装 ", "Palico loadout ", "オトモセット ")) + std::to_string(n) : text, n});
    }
    return result;
}

std::vector<NamedLoadout> ListItemLoadouts()
{
    std::vector<NamedLoadout> r;
    const std::uintptr_t slot = SaveSlot();
    if (!slot) return r;
    std::uint8_t order[80];
    bool readable = false;
    ItemOrder(slot, order, &readable);
    if (!readable) return r;
    for (int d = 1; d <= 80; ++d) {
        const int st = order[d - 1] + 1;
        if (Rd<std::uint32_t>(slot + std::uintptr_t(st) * 0x768 + 0x278) == 0) continue;   // 空套装
        const std::uintptr_t a = ItemNameAt(slot, st);
        char name[0x101] = {};
        if (Readable(a, 0x100)) std::memcpy(name, reinterpret_cast<const void*>(a), 0x100);
        r.push_back({d, name[0] ? std::string(name) : std::string(i18n::Tr("道具套装 ", "Item loadout ", "アイテムセット ")) + std::to_string(d), st});
    }
    return r;
}

// 原版 IN-Q 的 config.txt 里，装备/道具存的是名字（它自己也只会按名字找）；
// 我们存编号。导入之后用当前存档里的名单把名字换成编号，换不到的留空并报告，
// 绝不写一个看着像编号、其实指向别的套装的数字。
int NormalizeEquipItemNumbers(Config& cfg)
{
    int lost = 0;
    const int changed = ::MigrateLoadoutRefs(cfg, ListEquipLoadouts(), ListItemLoadouts(), &lost);
    if (changed || lost) Log("import: 装备/道具名字换编号，改了 %d 处，%d 处对不上已留空", changed, lost);
    return lost;
}

// 老配置一次性迁移：0.7.1 及以前面板把装备/道具套装按名字存进 ini，删掉读取兼容之后
// 这些值就没人认识了。进存档后（拿得到名单）换一次编号，调用方存回 profile 即可。
int MigrateLoadoutRefs(Config& cfg)
{
    if (!::NeedsLoadoutMigration(cfg)) return 0;
    const std::vector<NamedLoadout> eq = ListEquipLoadouts();
    const std::vector<NamedLoadout> it = ListItemLoadouts();
    if (eq.empty() && it.empty()) {
        Log("config: 还没读到存档里的套装列表，稍后再把老格式的套装引用换成编号");
        return 0;
    }
    int lost = 0;
    const int changed = ::MigrateLoadoutRefs(cfg, eq, it, &lost);
    if (changed)
        Log("config: 老格式的套装引用换成编号，改了 %d 处，%d 处对不上已留空（旧名字请在套装页重选）",
            changed, lost);
    return changed;
}

namespace {
// Run OUTSIDE Tick's ActiveCall: draining our own inflight token would deadlock.
// Revalidate after draining: a hook may have advanced/completed the stage, or
// started loading, between the timeout sample and closing the entrances.
bool CheckRestartWatchdog(const Config& cfg, std::uint64_t now)
{
    const int stage = g.restart;
    if (!g_restartWatchdog.Step(now, stage, ReadLoading(), cfg.enabled && Enabled()))
        return false;
    const bool wasEnabled = Enabled();
    CloseAndDrain();
    const bool recover = cfg.enabled && wasEnabled && g.restart == stage &&
                         ReadLoading() == RestartWatchdog::Loading::Idle;
    if (recover) {
        RestoreRadial();
        ClearPendingAfterDrain();
        Log("restart watchdog: stage %d stalled for at least 12000 ms; pending work cancelled", stage);
    } else {
        g_restartWatchdog.Reset();
    }
    // No ApplyOptions / SetEnabled(true): preserve both effective user options
    // and entered-quest baseline, and do not touch the persistent Config.
    if (wasEnabled) OpenEntrances();
    if (recover) Chat(i18n::Tr("Better-IN-Q：重开被游戏挡住了，已安全复位，可以再按一次",
                              "Better-IN-Q: restart stalled; safely reset, you can try again",
                              "Better-IN-Q：再開処理が停止したため安全にリセットしました。再試行できます"));
    return recover;
}
// Recover from the MHW:I 15.23 sQuest::update case 7 softlock (0x141b61303):
// if sQuest::LeaveQuest zeroes +0x54/+0x58 while +0x38 is 5/6/7, case 7 loops
// forever checking (sQuest+0x58 < 4). Writing +0x58 = 6 routes case 7 through
// 0x141b6149c -> ExitQuest (FUN_141b51fb0 returns early for 0x58 == 6) -> hub.
bool g_stuckTeardownTiming = false;
std::uint64_t g_stuckTeardownSince = 0;
constexpr std::uint64_t kStuckTeardownTimeoutMs = 2000;

bool IsStuckQuestTeardown(std::uintptr_t q)
{
    if (!q || !Readable(q + 0x38, 4) || !Readable(q + 0x4C, 4) ||
        !Readable(q + 0x54, 4) || !Readable(q + 0x58, 4) ||
        !Readable(q + 0x291D4, 4))
        return false;
    return Rd<std::uint32_t>(q + 0x38) == 7U &&
           Rd<std::uint32_t>(q + 0x4C) == 0xFFFFFFFFU &&
           Rd<std::uint32_t>(q + 0x54) == 0U &&
           Rd<std::uint32_t>(q + 0x58) < 4U &&
           Rd<std::uint32_t>(q + 0x291D4) <= 8U;
}

bool CheckNetworkErrorCancel(const Config& cfg)
{
    if (!cfg.enabled || !Enabled()) return false;
    const int stage = g.restart;
    if (stage == 0) return false;
    const bool modalOpen = IsNetworkErrorWindowOpenOrQueued();
    const bool offlinePending = IsOfflineTransitionPending();
    if (!modalOpen && !offlinePending) return false;
    // Allow g.restart == 1 with only offlinePending (no active error modal) to
    // proceed to OnApplyResetAndEquip, which performs a safe reset back to hub.
    if (stage == 1 && !modalOpen) return false;

    const bool wasEnabled = Enabled();
    CloseAndDrain();
    const bool modalNow = IsNetworkErrorWindowOpenOrQueued();
    const bool offlineNow = IsOfflineTransitionPending();
    const bool cancel = cfg.enabled && wasEnabled && g.restart != 0 &&
                        (modalNow || (offlineNow && g.restart >= 2));
    if (cancel) {
        LogResetDiag("tick_neterr_cancel");
        const bool needHubReturn = (stage >= 3) && ShouldRecoverHubLoad(P(pQuest), P(pMhArea));
        RestoreRadial();
        ClearPendingAfterDrain();
        if (needHubReturn) g_pendingHubReturn.store(true, std::memory_order_release);
        Log("network error guard: cancelled restart stage %d (modal=%d offline=%d hubReturn=%d)",
            stage, modalNow ? 1 : 0, offlineNow ? 1 : 0, needHubReturn ? 1 : 0);
    }
    if (wasEnabled) OpenEntrances();
    if (cancel) Chat(NetworkErrorCancelText());
    return cancel;
}

bool CheckStuckQuestTeardown(const Config& cfg, std::uint64_t now)
{
    if (!cfg.enabled || !Enabled() || !g_ready || IsNetworkErrorWindowOpenOrQueued()) {
        g_stuckTeardownTiming = false;
        g_stuckTeardownSince = 0;
        return false;
    }
    const std::uintptr_t q = P(pQuest);
    if (!IsStuckQuestTeardown(q)) {
        g_stuckTeardownTiming = false;
        g_stuckTeardownSince = 0;
        return false;
    }
    if (!g_stuckTeardownTiming || now < g_stuckTeardownSince) {
        g_stuckTeardownTiming = true;
        g_stuckTeardownSince = now;
        return false;
    }
    if (now - g_stuckTeardownSince < kStuckTeardownTimeoutMs) return false;

    const bool wasEnabled = Enabled();
    CloseAndDrain();
    bool recovered = false;
    const std::uintptr_t qNow = P(pQuest);
    if (cfg.enabled && wasEnabled && !IsNetworkErrorWindowOpenOrQueued() && IsStuckQuestTeardown(qNow)) {
        LogResetDiag("stuck_teardown_before");
        RestoreRadial();
        ClearPendingAfterDrain();
        const std::uint32_t prevResEnd = Rd<std::uint32_t>(qNow + 0x58);
        const std::uint32_t dest = Rd<std::uint32_t>(qNow + 0x291D4);
        if (dest == 2U || dest == 3U || dest == 8U)
            Wr<std::uint32_t>(qNow + 0x291D4, 5U); // return to hub instead of broken quest map
        Wr<std::uint32_t>(qNow + 0x58, 6U);
        recovered = true;
        Log("network error recovery: sQuest stuck at stage=7 qid=-1 result=0/%u; triggered clean hub exit (prev dest=%u)",
            prevResEnd, dest);
    }
    g_stuckTeardownTiming = false;
    g_stuckTeardownSince = 0;
    if (wasEnabled) OpenEntrances();
    if (recovered) Chat(i18n::Tr("Better-IN-Q：检测到断线导致的任务退出卡死，已触发安全返回据点",
                                 "Better-IN-Q: detected disconnect quest-exit softlock; triggering safe return to hub",
                                 "Better-IN-Q：回線切断によるクエスト終了スタックを検出したため、拠点への安全な帰還を実行しました"));
    return recovered;
}

// Post-ExitQuest / post-BaseLoad2 black-screen detector & recovery:
// Watches sQuest+0x38==1 on a non-hub map (either id==-1/res==0 or id!=-1/res==1).
// Logs diagnostic snapshots (read-only) and, if stuck pure black (f50==1, load==0)
// with no stage load pending, queues a safe game-thread hub return once.
bool g_postExitDiagTiming = false;
std::uint64_t g_postExitDiagSince = 0;
std::uint32_t g_postExitDiagArea = 0;
bool g_postExitDiagLogged = false;
bool g_postExitDiagLoggedNoModal = false;
bool g_postExitRecoveryQueued = false;

void CheckStuckPostExitDiag(const Config& cfg, std::uint64_t now)
{
    if (!cfg.enabled || !Enabled() || !g_ready) {
        g_postExitDiagTiming = false;
        g_postExitDiagSince = 0;
        g_postExitDiagArea = 0;
        g_postExitDiagLogged = false;
        g_postExitDiagLoggedNoModal = false;
        g_postExitRecoveryQueued = false;
        return;
    }
    const std::uintptr_t q = P(pQuest);
    const std::uintptr_t area = P(pMhArea);
    if (!ShouldRecoverHubLoad(q, area)) {
        g_postExitDiagTiming = false;
        g_postExitDiagSince = 0;
        g_postExitDiagArea = 0;
        g_postExitDiagLogged = false;
        g_postExitDiagLoggedNoModal = false;
        g_postExitRecoveryQueued = false;
        return;
    }
    const std::uint32_t cur = Rd<std::uint32_t>(area + kAreaCurId);
    if (!g_postExitDiagTiming || g_postExitDiagArea != cur || now < g_postExitDiagSince) {
        g_postExitDiagTiming = true;
        g_postExitDiagArea = cur;
        g_postExitDiagSince = now;
        g_postExitDiagLogged = false;
        g_postExitDiagLoggedNoModal = false;
        g_postExitRecoveryQueued = false;
        return;
    }
    if (now - g_postExitDiagSince < kStuckTeardownTimeoutMs) return;
    const bool modalOpen = IsNetworkErrorWindowOpenOrQueued();
    if (!g_postExitDiagLogged) {
        g_postExitDiagLogged = true;
        if (!modalOpen) g_postExitDiagLoggedNoModal = true;
        LogResetDiag(modalOpen ? "stuck_post_exit_modal" : "stuck_post_exit_nomodal");
    } else if (!modalOpen && !g_postExitDiagLoggedNoModal) {
        g_postExitDiagLoggedNoModal = true;
        LogResetDiag("stuck_post_exit_after_modal");
    }
    // If stuck pure black with no active load or restart, queue safe hub return once.
    const std::uintptr_t fade = P(pMhFade);
    const std::uintptr_t ui = Ui();
    const std::uintptr_t load = ui ? P(ui + 0x20) : 0;
    const bool isBlack = fade && Readable(fade + kFadeBlackFlag, 1) && Rd<std::uint8_t>(fade + kFadeBlackFlag) != 0U;
    const bool isIdle = !load || (Readable(load + 0x1D04, 4) && Rd<std::uint32_t>(load + 0x1D04) == 0U);
    if (!g_postExitRecoveryQueued && g.restart == 0 && isBlack && isIdle) {
        g_postExitRecoveryQueued = true;
        g_pendingHubReturn.store(true, std::memory_order_release);
        LogResetDiag("stuck_post_exit_queue_hub_return");
    }
}
} // namespace

// Recover `sMhWwiseManager+0x990` if a restart cuts off a kill-cam or Alatreon
// failure cutscene before it re-enables player-relative attenuation.
void EarTick(bool loading, std::uint64_t now)
{
    static earfix::Keeper s_ear;
    static int s_known = -1;
    if (s_known < 0) {
        s_known = earfix::Known() ? 1 : 0;
        Log(s_known ? "earfix: enabled (sMhWwiseManager+0x990 guard)"
                    : "earfix: signature mismatch, disabled");
    }
    if (!s_known) return;
    const int r = s_ear.Step(loading, now);
    if (r & earfix::Keeper::kRestored) Log("earfix: restored flag=1 on loading begin");
    else if (r & earfix::Keeper::kTimeout) Log("earfix: restored flag=1 after >30s stuck off");
    else if (r & earfix::Keeper::kChanged) Log("earfix: flag=%d", s_ear.last);
}

// ---------------------------------------------------------------------------
//  每 100ms（CT 的 Lua 定时器）
// ---------------------------------------------------------------------------
void Tick(const Config& cfg)
{
    const std::uint64_t tickNow = ::GetTickCount64();
    if (CheckNetworkErrorCancel(cfg)) return;
    if (CheckStuckQuestTeardown(cfg, tickNow)) return;
    CheckStuckPostExitDiag(cfg, tickNow);
    if (CheckRestartWatchdog(cfg, tickNow)) return;
    ActiveCall call;
    if (!call) return;
    // Restoration is bound to the saved slot, not today's UI chain. Even when
    // UiBase/UI disappears this must undo the preceding tick's temporary byte.
    RestoreRadial();
    if (!cfg.enabled) return;
    if (g_deferredUnsafeEquipWarning.exchange(false, std::memory_order_acq_rel)) WarnUnsafeEquipOnce();
    std::uint32_t itemStage = 0;
    if (g_immediateSetItem && (g_explicitHubItem ? !SafeImmediateEquip() : (!ItemSelectionContext(itemStage) || itemStage != g_immediateItemStage))) {
        g_pendingSetItem = 0; g_explicitHubItem = false;
        g_immediateSetItem = false;
        g_hasPendingLink = false;
    }
    const std::uintptr_t uib = P(pUiBase);
    if (!uib) return;
    const std::uintptr_t pui = P(uib + 0x278);
    if (!pui) return;
    const std::uintptr_t pload = P(pui + 0x20);
    const std::uintptr_t piui = P(pui + 0x170);
    const std::uintptr_t slot = SaveSlot();

    // Observe loading even when the command UI disappears: a loading edge is
    // not a new quest. Only a stable hub -> stable quest transition can apply.
    const auto q = P(pQuest);
    const int stage = q && Readable(q + 0x38, 4) ? int(Rd<std::uint32_t>(q + 0x38)) : 0;
    const bool idle = pload && Readable(pload + 0x1D04, 4) && Rd<std::uint32_t>(pload + 0x1D04) == 0;
    const bool loading = pload && Readable(pload + 0x1D04, 4) && Rd<std::uint32_t>(pload + 0x1D04) != 0;
    EarTick(loading, tickNow);
    // Publish a slot-bound selection, but never submit on arrival. The actual
    // call runs on the game's GUI thread immediately before normal departure.
    const LoadoutSet* departureSet = cfg.FindSetById(cfg.activeSet);
    const int departureDisplay = departureSet ? ResolveItem(departureSet->item) : 0;
    if (g_departureSlot.load(std::memory_order_acquire) != slot) {
        g_departureItem.store(0, std::memory_order_release);
        g_departureSlot.store(slot, std::memory_order_release);
    }
    g_departureItem.store(departureDisplay, std::memory_order_release);
    const bool canSubmitItem = idle && g.restart == 0 &&
        (stage == 1 || stage == 2 || stage == 0xD);

    // 手动补全快捷键：只补当前套装的道具数量，不换套装。
    if (g_refillRequest.exchange(false) && canSubmitItem) {
        const LoadoutSet* active = nullptr;
        for (const auto& s : cfg.sets) if (s.id == cfg.activeSet) { active = &s; break; }
        const int display = active ? ResolveItem(active->item) : 0;
        const int st = (slot && display > 0) ? ItemStoreOfDisplay(slot, display) : 0;
        if (st) {
            // 走游戏自己的“套用道具套装”命令：道具袋、快捷栏登录和排列一起换，
            // 不会只改袋子内容而把快捷栏留在上一套。
            g_pendingSetItem = display;
            g_immediateSetItem = false;
        }
        else Chat(i18n::Tr("Better-IN-Q：当前套装没有道具套装，没法补全",
                           "Better-IN-Q: this loadout has no item loadout to refill",
                           "Better-IN-Q：このセットにはアイテムセットがないため補充できません"));
    }

    // 道具套装（通过 UI 命令让游戏自己套用）
    if (g_pendingSetItem > 0 && slot && piui && canSubmitItem) {
        g_immediateSetItem = false;
        const int n = g_pendingSetItem;                    // 显示编号（套用命令要它）
        const bool forcedHub = g_explicitHubItem;
        g_pendingSetItem = 0; g_explicitHubItem = false;
        const int st = ItemStoreOfDisplay(slot, n);         // 数据真正在哪一格
        const std::uint32_t valid = st ? Rd<std::uint32_t>(slot + std::uintptr_t(st) * 0x768 + 0x278) : 0;
        if (valid != 0) {
            const bool ownCommand = forcedHub || g_itemCommandOverride.load(std::memory_order_acquire);
            if (g_hasPendingLink && !ownCommand) {
                g_savedRadial = Rd<std::uint8_t>(slot + 0x140415);
                g_savedRadialSlot = slot;
                Wr<std::uint8_t>(slot + 0x140415, g_pendingLink ? 1 : 2);
                g_hasPendingLink = false;
            }
            // Publish the mode inside our callable, not in the user's save.
            // Auto-apply intentionally includes radial when linkRadial wasn't explicitly overridden to false;
            // explicit hub/API requests honoring linkRadial=false encode bit 0 (1 = leave radial unchanged).
            const std::uint32_t leaveRadialBit = (ownCommand && g_hasPendingLink && !g_pendingLink) ? 1u : 0u;
            const std::uint32_t modeWord = (forcedHub ? kExplicitHubItem : 0u) | leaveRadialBit;
            Wr<std::uint64_t>(uib + 0x4F60, ownCommand
                ? reinterpret_cast<std::uintptr_t>(g_itemCommandTable) : kItemLoadoutCmd);
            Wr<std::uint64_t>(uib + 0x4F68, (std::uint64_t)(n - 1) |
                (std::uint64_t(modeWord) << 32));
            g_explicitHubItem = false;
            if (ownCommand) g_hasPendingLink = false;
            Wr<std::uint64_t>(uib + 0x4F98, uib + 0x4F60);
            Wr<std::uint64_t>(uib + 0x4FA0, piui);
            Wr<std::uint64_t>(uib + 0x4FA8, uib + 0xF6B0);
            Wr<std::uint64_t>(uib + 0x4FB0, uib + 0x4FB8);
            Wr<std::uint64_t>(uib + 0x4FB8, piui);
            Wr<std::uint64_t>(uib + 0x4FC0, uib + 0x4FA0);
            Wr<std::uint64_t>(uib + 0x4FD0, piui);
            Wr<std::uint64_t>(uib + 0x4FD8, 1);
            Wr<std::uint64_t>(uib + 0x4FE0, kItemLoadoutCmd2);
            Wr<std::uint64_t>(uib + 0x5018, uib + 0x4FE0);
            Wr<std::uint64_t>(uib + 0x8F60, 1);
            // 据点、任务、探索都补：记录里的数量就是这套的满值。
            g_refillPlan = {slot, st, ::GetTickCount64() + 2000, false, true};
            Log("item loadout %d 已提交（联动快捷栏 %d）", n, g_savedRadial == -1 ? -1 : (g_pendingLink ? 1 : 2));
        } else {
            ChatOnce(ChatNotice::EmptyItem, i18n::Fmt(i18n::Tr("Better-IN-Q：道具套装 %d 是空的",
                                    "Better-IN-Q: item loadout %d is empty",
                                    "Better-IN-Q：アイテムセット %d は空です"), n));
        }
    }

    if (canSubmitItem) ServiceItemRefill(slot, ::GetTickCount64());
    else g_refillPlan = {};

    // 猫饭：只在明确选中预设时于读盘期间写入本机玩家在名册里的那一格（见 meal_roster.h）。
    // 未选（0/-1）不覆盖；数值相同不能证明是我们写的，也可能是玩家手动吃的。
    if (pload && Rd<std::uint32_t>(pload + 0x1D04) != 0) {
        const std::uintptr_t mealAddr = MealAddr();
        auto it = cfg.foods.find((int)g.food);
        if (mealAddr && g.food > 0 && it != cfg.foods.end()) {
            const FoodPreset& f = it->second;
            // 空预设是「清空猫饭」，耐力照 0 写；正常一顿饭食堂只给 +50。
            const std::int32_t stamina = canteen::Neutral(f.hp, f.stamina, f.attack, f.defense, f.elemRes, f.skill) ? 0 : 2;
            const std::int32_t v[8] = {f.hp, stamina, f.attack, f.defense, f.elemRes,
                                       f.skill[0], f.skill[1], f.skill[2]};
            for (int i = 0; i < 8; ++i) Wr<std::int32_t>(mealAddr + i * 4, v[i]);
        }
    }

    // 全局任务跟着「实际进去了的那一关」走。游戏把最后一次进的任务记在 pui+0x3B8 的 +0x2B94，
    // 我们重开的、玩家自己在柜台接的都会更新 —— 发现变了就交给主循环写进全局任务。
    // （不能只在「取消套用」那一刻改：那时玩家可能已经又打了别的关。）
    if (const std::uintptr_t last = P(pui + 0x3B8)) {
        const std::uint32_t entered = Rd<std::uint32_t>(last + 0x2B94);
        if (gamedata::ValidQuestId((int)entered) && (int)entered != g_enteredSeen) {
            g_enteredSeen = (int)entered;
            g_enteredQuest.store((int)entered);
        }
    }

    // 钩子里攒下的提示
    const std::uint32_t m = TakeMsgBits();
    if (m) {
        if (m & kMsgEquip) ChatOnce(ChatNotice::InvalidEquip, i18n::Tr("Better-IN-Q：这个装备套装是空的或无效",
                                         "Better-IN-Q: that loadout is empty or invalid",
                                         "Better-IN-Q：その装備セットは空か無効です"));
        if (m & kMsgQuest) ChatOnce(ChatNotice::QuestAcceptFailed, i18n::Tr("Better-IN-Q：接任务失败（没选过任务？）",
                                         "Better-IN-Q: could not accept the quest (no quest picked yet?)",
                                         "Better-IN-Q：クエストを受けられませんでした（まだ選んでいませんか？）"));
        if (m & kMsgCant) ChatOnce(ChatNotice::CannotRestart, i18n::Tr("Better-IN-Q：现在不能重开",
                                        "Better-IN-Q: cannot restart right now",
                                        "Better-IN-Q：今は再開できません"));
        if (m & kMsgWindow) ChatOnce(ChatNotice::CloseWindows, i18n::Tr("Better-IN-Q：请先关闭所有窗口",
                                          "Better-IN-Q: close all windows first",
                                          "Better-IN-Q：先にすべてのウィンドウを閉じてください"));
        if (m & kMsgNoQuest) ChatOnce(ChatNotice::NoQuest, i18n::Tr("Better-IN-Q：现在不在任务里，没有可重置的",
                                           "Better-IN-Q: not in a quest, nothing to reset",
                                           "Better-IN-Q：クエスト中ではないのでリセットできません"));
        if (m & kMsgNetError) Chat(NetworkErrorCancelText());
    }
}

} // namespace inq
