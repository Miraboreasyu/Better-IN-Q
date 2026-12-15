#include "cursorfilter.h"

#include "hook.h"
#include "i18n.h"
#include "log.h"

#include <windows.h>
#include <cstdint>
#include <atomic>
#include <mutex>
#include <cstdio>

namespace cursorfilter {
namespace {

typedef BOOL(WINAPI* SetPosFn)(int, int);
typedef BOOL(WINAPI* GetPosFn)(LPPOINT);
typedef BOOL(WINAPI* ClipFn)(const RECT*);
typedef BOOL(WINAPI* GetClipFn)(LPRECT);

// 原函数（GetProcAddress 拿的）。换指针时要跳过这张表本身，理由同 padfilter。
struct Orig {
    SetPosFn setPos;
    GetPosFn getPos;
    ClipFn clip;
} g_orig = {};

std::mutex g_mx;         // 钩子在游戏线程里跑，SetBlock 在主循环里调
TestOps g_testOps = {};
bool g_hasTestOps = false;
bool g_block = false;
POINT g_pos = {};        // 面板开着时游戏读到的光标位置
bool g_moved = false;    // 面板开着时游戏挪过光标 → 关面板时真挪过去
bool g_clipOn = false;   // 游戏要的锁定范围（g_clipOn=false 表示不锁）
RECT g_clip = {};
bool g_clipDirty = false;   // 面板开着期间锁定范围被动过 → 关面板时要按游戏的意思重设
bool g_installed = false;
std::atomic<long> g_reads{0};   // 面板开着时游戏读了几次光标位置（诊断）

SetPosFn ActiveSetPos() { return (g_hasTestOps && g_testOps.setPos) ? g_testOps.setPos : g_orig.setPos; }
GetPosFn ActiveGetPos() { return (g_hasTestOps && g_testOps.getPos) ? g_testOps.getPos : g_orig.getPos; }
ClipFn ActiveClip() { return (g_hasTestOps && g_testOps.clip) ? g_testOps.clip : g_orig.clip; }
GetClipFn ActiveGetClip() { return (g_hasTestOps && g_testOps.getClip) ? g_testOps.getClip : ::GetClipCursor; }

// 诊断：游戏每帧调了这些钩子几次、每次花多久（日志 perf 行）
std::atomic<long long> g_calls{0}, g_us{0}, g_maxUs{0};

long long NowUs()
{
    static const long long freq = [] { LARGE_INTEGER f; ::QueryPerformanceFrequency(&f); return f.QuadPart; }();
    if (freq <= 0) return 0;
    LARGE_INTEGER t;
    ::QueryPerformanceCounter(&t);
    return (t.QuadPart / freq) * 1000000LL + ((t.QuadPart % freq) * 1000000LL) / freq;
}

void Rec(long long t0)
{
    g_calls.fetch_add(1, std::memory_order_relaxed);
    const long long d = NowUs() - t0;
    g_us.fetch_add(d, std::memory_order_relaxed);
    long long m = g_maxUs.load(std::memory_order_relaxed);
    while (d > m && !g_maxUs.compare_exchange_weak(m, d, std::memory_order_relaxed)) {}
}

// 钩子都在锁里调原函数：SetBlock 改状态和游戏改光标不会交错（两者都不会回调进来）
BOOL WINAPI HkSetCursorPos(int x, int y)
{
    const long long t0 = NowUs();
    BOOL r;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        if (!g_block) r = ActiveSetPos()(x, y);
        else {
            g_pos = {x, y};
            g_moved = true;
            r = TRUE;
        }
    }
    Rec(t0);
    return r;
}

BOOL WINAPI HkGetCursorPos(LPPOINT p)
{
    const long long t0 = NowUs();
    BOOL r;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        if (!g_block || !p) r = ActiveGetPos()(p);
        else {
            ++g_reads;
            *p = g_pos;
            r = TRUE;
        }
    }
    Rec(t0);
    return r;
}

BOOL WINAPI HkClipCursor(const RECT* r)
{
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_block) return ActiveClip()(r);
    g_clipOn = r != nullptr;
    if (r) g_clip = *r;
    g_clipDirty = true;
    return TRUE;
}

bool IsWholeScreen(const RECT& r)
{
    if (g_hasTestOps && g_testOps.virtualScreen.right > g_testOps.virtualScreen.left &&
        g_testOps.virtualScreen.bottom > g_testOps.virtualScreen.top) {
        const RECT& v = g_testOps.virtualScreen;
        return r.left <= v.left && r.top <= v.top && r.right >= v.right && r.bottom >= v.bottom;
    }
    const int x = ::GetSystemMetrics(SM_XVIRTUALSCREEN), y = ::GetSystemMetrics(SM_YVIRTUALSCREEN);
    return r.left <= x && r.top <= y && r.right >= x + ::GetSystemMetrics(SM_CXVIRTUALSCREEN) &&
           r.bottom >= y + ::GetSystemMetrics(SM_CYVIRTUALSCREEN);
}

// 前台窗口是本进程的，就当它是游戏窗口，取客户区的屏幕坐标
bool GameWindowRect(RECT& r)
{
    if (g_hasTestOps) {
        if (!g_testOps.hasGameWindow) return false;
        r = g_testOps.gameWindow;
        return r.right > r.left && r.bottom > r.top;
    }
    HWND h = ::GetForegroundWindow();
    DWORD pid = 0;
    if (!h || !::GetWindowThreadProcessId(h, &pid) || pid != ::GetCurrentProcessId()) return false;
    if (!::GetClientRect(h, &r)) return false;
    ::MapWindowPoints(h, nullptr, reinterpret_cast<POINT*>(&r), 2);
    return r.right > r.left && r.bottom > r.top;
}

} // namespace

void SetTestOps(const TestOps* ops)
{
    std::lock_guard<std::mutex> lk(g_mx);
    if (ops) {
        g_testOps = *ops;
        g_hasTestOps = true;
    } else {
        g_testOps = {};
        g_hasTestOps = false;
    }
}

bool Install(std::string& info)
{
    if (g_installed) return true;
    HMODULE u = ::GetModuleHandleW(L"user32.dll");
    if (!u) { info = i18n::Tr("user32 还没加载", "user32 is not loaded yet", "user32 がまだ読み込まれていません"); return false; }
    // 先填好原函数再换指针：换完的下一瞬间游戏就可能调进来
    g_orig.setPos = reinterpret_cast<SetPosFn>(::GetProcAddress(u, "SetCursorPos"));
    g_orig.getPos = reinterpret_cast<GetPosFn>(::GetProcAddress(u, "GetCursorPos"));
    g_orig.clip = reinterpret_cast<ClipFn>(::GetProcAddress(u, "ClipCursor"));
    if (!g_orig.setPos || !g_orig.getPos || !g_orig.clip) {
        info = i18n::Tr("user32 里找不到光标函数", "no cursor functions found in user32", "user32 にカーソル関数が見つかりません");
        return false;
    }

    const std::uintptr_t exe = reinterpret_cast<std::uintptr_t>(::GetModuleHandleW(nullptr));
    const struct { const char* name; void* fn; void* hk; } fns[] = {
        {"SetCursorPos", reinterpret_cast<void*>(g_orig.setPos), reinterpret_cast<void*>(HkSetCursorPos)},
        {"GetCursorPos", reinterpret_cast<void*>(g_orig.getPos), reinterpret_cast<void*>(HkGetCursorPos)},
        {"ClipCursor", reinterpret_cast<void*>(g_orig.clip), reinterpret_cast<void*>(HkClipCursor)},
    };
    static int hits[3] = {};   // 累计：没装成会重试，前几次换掉的不会再被找到
    info.clear();
    for (int i = 0; i < 3; ++i) {
        std::string where;
        const int n = hook::ReplaceModulePointers(exe, fns[i].fn, fns[i].hk, &g_orig, &g_orig + 1, &where);
        if (n) Log("cursorfilter: 换掉 %s处的 %s", where.c_str(), fns[i].name);
        hits[i] += n;
        info += std::string(i ? i18n::Tr("，", ", ", "、") : "") + fns[i].name + " x" + std::to_string(hits[i]);
    }
    if (!hits[0]) return false;
    // 只换到 SetCursorPos：面板开着时游戏读到的是真实位置，会以为鼠标在动。
    // 光标照样不会被拽回中间，只是视角可能跟着转，记一笔方便查。
    if (!hits[1]) info += i18n::Tr("（没换到 GetCursorPos，面板开着时视角可能跟着鼠标转）",
                                   " (GetCursorPos not patched: with the panel open the camera may follow the mouse)",
                                   "（GetCursorPos を差し替えられず、パネル表示中は視点がマウスに反応する場合があります）");
    g_installed = true;
    return true;
}

bool Installed() { return g_installed; }

void SetBlock(bool block)
{
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_installed || block == g_block) return;
    const GetPosFn getPos = ActiveGetPos();
    const SetPosFn setPos = ActiveSetPos();
    const ClipFn clip = ActiveClip();
    const GetClipFn getClip = ActiveGetClip();
    if (block) {
        // 从这一刻起游戏读到的光标位置不再变
        if (!getPos(&g_pos)) g_pos = {};
        g_moved = false;
        // 游戏正锁着光标的话记下来，换成锁在游戏窗口里：面板能点到，光标也跑不出窗口
        RECT cur{}, win{};
        g_clipOn = getClip(&cur) && !IsWholeScreen(cur);
        g_clip = cur;
        g_clipDirty = g_clipOn;
        if (g_clipOn) clip(GameWindowRect(win) ? &win : nullptr);
    } else {
        // 真实运行中若游戏窗口已销毁或失焦，只解除可能残留的裁剪框，绝不瞬移或重锁桌面光标。
        bool restoreToGame = g_hasTestOps;
        if (!restoreToGame) {
            const HWND fg = ::GetForegroundWindow();
            DWORD pid = 0;
            if (fg && ::IsWindow(fg)) ::GetWindowThreadProcessId(fg, &pid);
            restoreToGame = (pid == ::GetCurrentProcessId());
        }
        if (restoreToGame) {
            if (g_moved) setPos(g_pos.x, g_pos.y);   // 放回游戏想放的地方，关面板那一帧视角不会猛跳
            if (g_clipDirty) clip(g_clipOn ? &g_clip : nullptr);
        } else if (g_clipDirty) {
            clip(nullptr);
        }
    }
    g_block = block;
}

void ResetStats() { g_reads.store(0, std::memory_order_relaxed); }

std::string Stats()
{
    const long long n = g_calls.load(std::memory_order_relaxed);
    const long long us = g_us.load(std::memory_order_relaxed);
    const long long mx = g_maxUs.load(std::memory_order_relaxed);
    char b[128];
    std::snprintf(b, sizeof(b), "GetCursorPos=%ld 调用=%lld 次 平均=%.2f us 最大=%.1f us",
                  g_reads.load(std::memory_order_relaxed), n, n ? double(us) / double(n) : 0.0, double(mx));
    return b;
}

} // namespace cursorfilter
