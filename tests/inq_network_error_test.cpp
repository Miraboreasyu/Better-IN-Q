// White-box test for network error collision guards and stuck-teardown recovery.
#include "../src/inq.cpp"
#include <cstdio>
#include <cstring>
#include <vector>

static int failures = 0, chats = 0, resetCalls = 0, diagLogs = 0;
static int cancelQuestCalls = 0, spawnCalls = 0, loadStageCalls = 0;
static std::uint32_t lastSpawnFlag = 0, lastLoadStage = 0;
static std::uint8_t lastLoadFlag = 0;
static char lastDiag[512] = {};
void Log(const char* fmt, ...)
{
    if (fmt && std::strncmp(fmt, "diag[", 5) == 0) {
        ++diagLogs;
        std::snprintf(lastDiag, sizeof(lastDiag), "%s", fmt);
    }
}
void Chat(const std::string&) { ++chats; }
#define CHECK(c, label) do { if (!(c)) { std::printf("FAIL: %s\n", label); ++failures; } } while (0)

template<class T> static void Put(std::uintptr_t a, T v)
{
    std::memcpy(reinterpret_cast<void*>(a), &v, sizeof(v));
}

static bool MapGlobal(std::uintptr_t a)
{
    const std::uintptr_t page = a & ~std::uintptr_t(0xFFFF);
    if (game::Writable(a, sizeof(std::uintptr_t))) return true;
    return ::VirtualAlloc(reinterpret_cast<void*>(page),
                          0x10000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) != nullptr;
}

static void __fastcall FakeResetFn(std::uintptr_t, float) { ++resetCalls; }
static void __fastcall FakeCancelQuestFn(std::uintptr_t) { ++cancelQuestCalls; }
static void __fastcall FakeAreaSetSpawnFn(std::uintptr_t, std::uint32_t f) { ++spawnCalls; lastSpawnFlag = f; }
static void __fastcall FakeAreaLoadStageFn(std::uintptr_t, std::uint32_t st, std::uint8_t f)
{
    ++loadStageCalls;
    lastLoadStage = st;
    lastLoadFlag = f;
}

static std::uintptr_t At(std::vector<unsigned char>& v)
{
    return reinterpret_cast<std::uintptr_t>(v.data());
}

int main()
{
    using namespace inq;
    if (!MapGlobal(game::pUiBase) || !MapGlobal(game::pMhNetwork) ||
        !MapGlobal(game::pQuest) || !MapGlobal(game::pPlayerB) ||
        !MapGlobal(game::pPlayerA) || !MapGlobal(game::pMhArea) ||
        !MapGlobal(game::pMhFade))
        return 2;

    std::vector<unsigned char> gui(0x15000), ui(0x400), load(0x1D20);
    std::vector<unsigned char> net(0x54000), quest(0x29400);
    std::vector<unsigned char> area(0xD400), fade(0x100);
    std::vector<unsigned char> errWin(0x2D00), pluralWin(0x2D00);
    std::vector<unsigned char> menuWrap(0x400), menuRdi(0x3000), menuRsi(0x3000);
    std::vector<unsigned char> playerBWrap(0x200), playerB(0x1200);
    std::vector<unsigned char> playerAWrap(0x200), playerA(0x8000);
    std::vector<unsigned char> questPrepare(0x2C00), questCounter(0x2A00);
    std::vector<unsigned char> ticketObj(0x2B00), otherObj(0x2B00);

    Put(game::pUiBase, At(gui));
    Put(At(gui) + 0x278, At(ui));
    Put(At(ui) + 0x20, At(load));
    Put(At(ui) + 0xA8, At(menuRdi) + 0xB0);
    Put(At(menuRdi) + 0xB0 + 0x260, At(menuRsi));
    Put(At(ui) + 0x3B8, At(questPrepare));
    Put(At(ui) + 0x3C8, At(questCounter));
    Put(game::pMhNetwork, At(net));
    Put(game::pQuest, At(quest));
    Put(game::pMhArea, At(area));
    Put(game::pMhFade, At(fade));
    Put(game::pPlayerB, At(playerBWrap));
    Put(At(playerBWrap) + 0x108, At(playerB));
    Put(game::pPlayerA, At(playerAWrap));
    Put(At(playerAWrap) + 0x108, At(playerA));

    g_ready = true;
    g_resetApplyFn = &FakeResetFn;
    g_areaSetSpawnFn = &FakeAreaSetSpawnFn;
    g_areaLoadStageFn = &FakeAreaLoadStageFn;
    g_questCancelAcceptedFn = &FakeCancelQuestFn;
    Config cfg;
    cfg.enabled = true;
    cfg.questId = 66845;
    SetEnabled(true);

    // 1. Network error detection predicates
    CHECK(!IsNetworkErrorWindowOpenOrQueued(), "clean GUI has no network error");
    CHECK(!IsOfflineTransitionPending(), "clean net has no offline popup");

    Put<std::uint32_t>(At(gui) + game::kGuiNetErrorQueueCount, 1);
    CHECK(IsNetworkErrorWindowOpenOrQueued(), "queued alert count detected");
    Put<std::uint32_t>(At(gui) + game::kGuiNetErrorQueueCount, 0);

    Put<std::uint8_t>(At(gui) + game::kGuiNetErrorWindowOpen, 1);
    CHECK(IsNetworkErrorWindowOpenOrQueued(), "cached error window flag detected");
    Put<std::uint8_t>(At(gui) + game::kGuiNetErrorWindowOpen, 0);

    Put<std::uint8_t>(At(gui) + game::kGuiPluralNetWindowOpen, 1);
    CHECK(IsNetworkErrorWindowOpenOrQueued(), "cached plural error window flag detected");
    Put<std::uint8_t>(At(gui) + game::kGuiPluralNetWindowOpen, 0);

    Put(At(gui) + game::kGuiNetErrorWindow, At(errWin));
    Put<std::uint8_t>(At(errWin) + 0xC, 0x0);
    Put<std::uint32_t>(At(errWin) + 0x2298, 0x80000000U);
    CHECK(!IsNetworkErrorWindowOpenOrQueued(), "dead error window ignored");
    Put<std::uint8_t>(At(errWin) + 0xC, 0x2);
    CHECK(IsNetworkErrorWindowOpenOrQueued(), "live error window detected same-frame");
    Put<std::uint32_t>(At(errWin) + 0x2298, 0);
    CHECK(!IsNetworkErrorWindowOpenOrQueued(), "closed live error window ignored");

    Put(At(gui) + game::kGuiPluralNetWindow, At(pluralWin));
    Put<std::uint8_t>(At(pluralWin) + 0xC, 0x2);
    Put<std::uint64_t>(At(pluralWin) + 0x2C68, 1);
    CHECK(IsNetworkErrorWindowOpenOrQueued(), "live plural window queue detected same-frame");
    Put<std::uint64_t>(At(pluralWin) + 0x2C68, 0);

    Put<std::uint8_t>(At(net) + game::kNetOfflinePopupPending, 1);
    CHECK(IsOfflineTransitionPending(), "offline transition pending detected");
    Put<std::uint8_t>(At(net) + game::kNetOfflinePopupPending, 0);

    // 2. RequestRestart / RequestResetOnly blocked when error modal open
    Put<std::uint8_t>(At(gui) + game::kGuiNetErrorWindowOpen, 1);
    const int prevChats = chats;
    RequestRestart(cfg);
    CHECK(g.restart == 0 && chats == prevChats + 1, "RequestRestart rejected during net error modal");
    RequestResetOnly();
    CHECK(g.restart == 0 && g.optResetOnly == 0 && chats == prevChats + 2,
          "RequestResetOnly rejected during net error modal");

    // 3. OnApplyResetAndEquip aborts cleanly when error modal opens after request
    g.restart = 1;
    g.optResetOnly = 1;
    g.equipLoadout = 0;
    g.palicoLoadout = 3;
    Put<std::uint32_t>(At(quest) + 0x38, 2);
    Put<std::uint32_t>(At(quest) + 0x54, 2);
    Ctx c{};
    c.rax = 0x71D0;
    c.rbx = 0x1000;
    OnApplyResetAndEquip(&c);
    CHECK(resetCalls == 0 && g.restart == 0 && g.optResetOnly == 0 && g.palicoLoadout == 0,
          "OnApplyResetAndEquip aborts without invoking resetFn during error modal");
    Put<std::uint8_t>(At(gui) + game::kGuiNetErrorWindowOpen, 0);

    // 4. With only offlinePending (no active modal), in-quest reset returns to hub (nextRestart=0)
    Put<std::uint8_t>(At(net) + game::kNetOfflinePopupPending, 1);
    g.restart = 1;
    g.optReset = 0;
    g.optAcceptOnly = 0;
    g.optResetOnly = 0;
    OnApplyResetAndEquip(&c);
    CHECK(resetCalls == 1 && g.restart == 0,
          "offlinePending allows safe reset to hub without skipping hub or auto-accept");

    // In hub with offlinePending, do not advance to g.restart = 3
    Put<std::uint32_t>(At(quest) + 0x38, 1);
    g.restart = 1;
    OnApplyResetAndEquip(&c);
    CHECK(g.restart == 0 && resetCalls == 1,
          "offlinePending in hub aborts instead of advancing to quest accept");

    // CheckNetworkErrorCancel keeps g.restart == 1 when only offlinePending is set
    g.restart = 1;
    CHECK(!CheckNetworkErrorCancel(cfg) && g.restart == 1,
          "CheckNetworkErrorCancel lets g.restart==1 proceed to safe hub reset under offlinePending");
    g.restart = 2;
    CHECK(CheckNetworkErrorCancel(cfg) && g.restart == 0,
          "CheckNetworkErrorCancel cancels g.restart==2 under offlinePending");
    Put<std::uint8_t>(At(net) + game::kNetOfflinePopupPending, 0);

    // 5. OnQuestLoad guards
    Ctx qc{};
    qc.rcx = At(ticketObj);
    g.questId = 66845;
    g.optReset = 0;
    g.optAcceptOnly = 0;

    // Direct restart must not accept while quest teardown is still running
    g.restart = 3;
    Put<std::uint32_t>(At(quest) + 0x38, 7);
    Put<std::uint32_t>(At(questPrepare) + 0x2B94, 66845);
    OnQuestLoad(&qc);
    CHECK(g.restart == 3 && game::Rd<std::uint64_t>(At(ticketObj) + 0x2930) == 0,
          "direct restart does not inject quest accept during teardown stage 7");

    // g.restart == 2 cancels on network error so BaseLoad2 returns to hub
    g.restart = 2;
    Put<std::uint8_t>(At(gui) + game::kGuiNetErrorWindowOpen, 1);
    OnQuestLoad(&qc);
    CHECK(g.restart == 0, "OnQuestLoad cancels g.restart==2 on net error");

    // g.restart == 3 cancels on network error without injecting command
    g.restart = 3;
    Put<std::uint32_t>(At(quest) + 0x38, 1);
    OnQuestLoad(&qc);
    CHECK(g.restart == 0 && game::Rd<std::uint64_t>(At(ticketObj) + 0x2930) == 0,
          "OnQuestLoad cancels g.restart==3 on net error");

    // g.restart == 4 cancels on network error without forcing depart
    g.restart = 4;
    Put<std::uint32_t>(At(questPrepare) + 0x28F0, 1);
    OnQuestLoad(&qc);
    CHECK(g.restart == 0 && game::Rd<std::uint32_t>(At(questPrepare) + 0x28F0) == 1,
          "OnQuestLoad cancels g.restart==4 without forcing depart");
    Put<std::uint8_t>(At(gui) + game::kGuiNetErrorWindowOpen, 0);

    // Arm AcceptOnly=1 cleanly, verify disarm on subsequent network error even with g.restart==0
    g.optAcceptOnly = 1;
    g.restart = 3;
    Put<std::uint32_t>(At(quest) + 0x38, 1);
    Put<std::uint32_t>(At(playerB) + 0x1138, 3);
    OnQuestLoad(&qc);
    CHECK(g.restart == 0 &&
          game::Rd<std::uint64_t>(At(ticketObj) + 0x2930) == game::kQuestAcceptCmd &&
          g_armedAcceptObj.load() == At(ticketObj),
          "AcceptOnly arms BIQ quest accept and records target object");

    // Unrelated object with kQuestAcceptCmd must NOT be disarmed
    Ctx otherCtx{};
    otherCtx.rcx = At(otherObj);
    Put<std::uint64_t>(At(otherObj) + 0x2930, game::kQuestAcceptCmd);
    Put<std::uint64_t>(At(otherObj) + 0x2968, At(otherObj) + 0x2930);
    Put<float>(At(otherObj) + 0x2AC8, 0.5f);
    Put<std::uint8_t>(At(gui) + game::kGuiNetErrorWindowOpen, 1);
    OnQuestLoad(&otherCtx);
    CHECK(game::Rd<std::uint64_t>(At(otherObj) + 0x2968) == At(otherObj) + 0x2930,
          "unrelated object with kQuestAcceptCmd is untouched");

    // BIQ-armed object IS disarmed on network error
    OnQuestLoad(&qc);
    CHECK(game::Rd<std::uint64_t>(At(ticketObj) + 0x2968) == 0 &&
          game::Rd<std::uint64_t>(At(ticketObj) + 0x2930) == 0 &&
          game::Rd<float>(At(ticketObj) + 0x2AC8) > 0.0f &&
          game::Rd<float>(At(ticketObj) + 0x2AC8) < 0.01f &&
          g_armedAcceptObj.load() == 0,
          "BIQ-armed quest accept disarmed safely on concurrent network error");
    Put<std::uint8_t>(At(gui) + game::kGuiNetErrorWindowOpen, 0);

    // CheckNetworkErrorCancel during g.restart==4 preserves g_armedAcceptObj so OnQuestLoad disarms
    g.optAcceptOnly = 0;
    g.restart = 3;
    Put<std::uint32_t>(At(quest) + 0x38, 1);
    OnQuestLoad(&qc);
    CHECK(g.restart == 4 && g_armedAcceptObj.load() == At(ticketObj), "armed for direct depart");
    Put<std::uint8_t>(At(gui) + game::kGuiNetErrorWindowOpen, 1);
    CHECK(CheckNetworkErrorCancel(cfg) && g.restart == 0 && g_armedAcceptObj.load() == At(ticketObj),
          "CheckNetworkErrorCancel preserves g_armedAcceptObj for game-thread disarm");
    OnQuestLoad(&qc);
    CHECK(game::Rd<std::uint64_t>(At(ticketObj) + 0x2968) == 0 && g_armedAcceptObj.load() == 0,
          "OnQuestLoad disarms after CheckNetworkErrorCancel");
    Put<std::uint8_t>(At(gui) + game::kGuiNetErrorWindowOpen, 0);

    // 6. Stuck sQuest::update case 7 softlock recovery
    Put<std::uint32_t>(At(quest) + 0x38, 7);
    Put<std::uint32_t>(At(quest) + 0x4C, 0xFFFFFFFFU);
    Put<std::uint32_t>(At(quest) + 0x54, 0);
    Put<std::uint32_t>(At(quest) + 0x58, 0);
    Put<std::uint32_t>(At(quest) + 0x291D4, 2); // quest-map destination

    // Must wait while error modal is still open
    Put<std::uint8_t>(At(gui) + game::kGuiNetErrorWindowOpen, 1);
    CHECK(!CheckStuckQuestTeardown(cfg, 1000) && !CheckStuckQuestTeardown(cfg, 5000),
          "stuck teardown recovery waits until error modal closes");
    Put<std::uint8_t>(At(gui) + game::kGuiNetErrorWindowOpen, 0);

    CHECK(!CheckStuckQuestTeardown(cfg, 6000), "starts stuck teardown timer");
    CHECK(!CheckStuckQuestTeardown(cfg, 7999), "no premature stuck teardown recovery");
    CHECK(CheckStuckQuestTeardown(cfg, 8000), "recovers stuck teardown after 2000 ms");
    CHECK(game::Rd<std::uint32_t>(At(quest) + 0x58) == 6U &&
          game::Rd<std::uint32_t>(At(quest) + 0x291D4) == 5U &&
          g.restart == 0,
          "recovery routes case 7 through hub exit (0x58=6, dest=5)");

    // Normal post-quest state (0x58 == 6) or active quest (0x4C != -1) must not trigger
    Put<std::uint32_t>(At(quest) + 0x58, 6);
    CHECK(!CheckStuckQuestTeardown(cfg, 20000), "normal 0x58==6 ignored");
    Put<std::uint32_t>(At(quest) + 0x58, 0);
    Put<std::uint32_t>(At(quest) + 0x4C, 66845);
    CHECK(!CheckStuckQuestTeardown(cfg, 30000), "active quest ignored");

    // 7. Read-only stuck post-ExitQuest diagnostic snapshot (st=1, qid=-1, res=0, non-hub area)
    Put<std::uint32_t>(At(quest) + 0x38, 1);
    Put<std::uint32_t>(At(quest) + 0x4C, 0xFFFFFFFFU);
    Put<std::uint32_t>(At(quest) + 0x54, 0);
    Put<std::uint32_t>(At(area) + game::kAreaCurId, 0x132); // Seliana Gathering Hub
    const int baseDiag = diagLogs;
    CheckStuckPostExitDiag(cfg, 40000);
    CheckStuckPostExitDiag(cfg, 45000);
    CHECK(diagLogs == baseDiag, "post-exit diag ignores hub stage");

    Put<std::uint32_t>(At(area) + game::kAreaCurId, 0x1A1); // st417 (Castle Schrade)
    Put<std::uint8_t>(At(gui) + game::kGuiNetErrorWindowOpen, 1);
    CheckStuckPostExitDiag(cfg, 50000);
    CheckStuckPostExitDiag(cfg, 51999);
    CHECK(diagLogs == baseDiag, "post-exit diag waits 2000 ms");
    CheckStuckPostExitDiag(cfg, 52000);
    CHECK(diagLogs == baseDiag + 1, "post-exit diag logs once while modal open");
    CheckStuckPostExitDiag(cfg, 55000);
    CHECK(diagLogs == baseDiag + 1, "post-exit diag does not spam while modal open");
    Put<std::uint8_t>(At(gui) + game::kGuiNetErrorWindowOpen, 0);
    CheckStuckPostExitDiag(cfg, 55100);
    CHECK(diagLogs == baseDiag + 2, "post-exit diag logs once more after modal closes");
    CheckStuckPostExitDiag(cfg, 60000);
    CHECK(diagLogs == baseDiag + 2, "post-exit diag does not spam after modal closes");
    CHECK(game::Rd<std::uint32_t>(At(quest) + 0x38) == 1U &&
          game::Rd<std::uint32_t>(At(area) + game::kAreaCurId) == 0x1A1U &&
          game::Rd<std::uint8_t>(At(area) + game::kAreaStageLoadPending) == 0U,
          "post-exit diag stays read-only when screen is not black");

    // 8. Post-BaseLoad2 black-screen hub-return recovery (reproduces 13:50:42 live softlock)
    cancelQuestCalls = spawnCalls = loadStageCalls = 0;
    lastSpawnFlag = lastLoadStage = 0;
    lastLoadFlag = 0xFF;
    Put<std::uint32_t>(At(quest) + 0x38, 1);
    Put<std::uint32_t>(At(quest) + 0x4C, 66845);
    Put<std::uint32_t>(At(quest) + 0x54, 1);
    Put<std::uint32_t>(At(quest) + 0x293D0, 0x132); // Seliana Gathering Hub
    Put<std::uint32_t>(At(area) + game::kAreaCurId, 0x1A1); // st417
    Put<std::uint32_t>(At(area) + game::kAreaPrevId, 0x132);
    Put<std::uint8_t>(At(area) + game::kAreaStageLoadPending, 0);
    Put<std::uint8_t>(At(area) + game::kAreaReturnTitle, 0);
    Put<std::uint32_t>(At(area) + game::kAreaReturnTitleStep, 0);
    Put<std::uint8_t>(At(fade) + game::kFadeBlackFlag, 1); // pure black
    Put<std::uint32_t>(At(load) + 0x1D04, 0);
    Put<std::uint8_t>(At(gui) + game::kGuiNetErrorWindowOpen, 1);
    g.restart = 4;
    OnQuestLoad(&qc);
    CHECK(g.restart == 0 && cancelQuestCalls == 1 && spawnCalls == 1 && lastSpawnFlag == 1 &&
          loadStageCalls == 1 && lastLoadStage == 0x132 && lastLoadFlag == 0,
          "OnQuestLoad g.restart==4 neterr on non-hub map cancels quest and triggers hub load");

    // Do NOT trigger spurious hub load when already in hub
    Put<std::uint32_t>(At(area) + game::kAreaCurId, 0x132);
    g.restart = 4;
    OnQuestLoad(&qc);
    CHECK(g.restart == 0 && loadStageCalls == 1,
          "OnQuestLoad g.restart==4 neterr in hub does not reload hub");

    // CheckNetworkErrorCancel at stage 3 on non-hub map queues g_pendingHubReturn for game thread
    Put<std::uint32_t>(At(area) + game::kAreaCurId, 0x1A1);
    Put<std::uint32_t>(At(quest) + 0x4C, 0xFFFFFFFFU);
    Put<std::uint32_t>(At(quest) + 0x54, 0);
    g.restart = 3;
    CHECK(CheckNetworkErrorCancel(cfg) && g.restart == 0 && g_pendingHubReturn.load(),
          "CheckNetworkErrorCancel at stage 3 on non-hub map queues hub return");
    OnApplyResetAndEquip(&c);
    CHECK(!g_pendingHubReturn.load() && cancelQuestCalls == 1 && loadStageCalls == 2 &&
          lastLoadStage == 0x132,
          "OnApplyResetAndEquip executes queued hub return without calling CancelQuest when qid==-1");

    // CheckStuckPostExitDiag queues hub return once when stuck pure black (f50==1, load==0)
    g_postExitDiagTiming = false;
    g_postExitRecoveryQueued = false;
    Put<std::uint8_t>(At(gui) + game::kGuiNetErrorWindowOpen, 0);
    CheckStuckPostExitDiag(cfg, 70000);
    CHECK(!g_pendingHubReturn.load(), "stuck black recovery waits 2000 ms");
    CheckStuckPostExitDiag(cfg, 72000);
    CHECK(g_pendingHubReturn.load(), "stuck black recovery queues hub return after 2000 ms");
    g_pendingHubReturn.store(false);
    CheckStuckPostExitDiag(cfg, 75000);
    CHECK(!g_pendingHubReturn.load(), "stuck black recovery queues only once per episode");

    // ClearPendingAfterDrain resets on SetEnabled(false)
    g_pendingHubReturn.store(true);
    SetEnabled(false);
    CHECK(!g_pendingHubReturn.load(), "SetEnabled(false) clears g_pendingHubReturn");

    std::printf("inq_network_error_test: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
