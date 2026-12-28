// Build this file as both a test DLL and its host. ExitProcess skips stack
// unwinding but still runs MSVC /MT DLL destructors, just like game shutdown.
#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <string>

enum Scenario { Finished, InFlight, Stop, Destroy, Retry, SubmitFailure, Queued, Exception, Count };

struct Deferred {
    PTP_SIMPLE_CALLBACK callback = nullptr;
    void* data = nullptr;
};

#ifdef BIQ_UPDATE_TEST_DLL
#include <winhttp.h>
#include <atomic>
#include <new>

static HANDLE entered, resumeRequest;
static std::atomic<int> calls{0};
static bool rejectSubmit;
static bool throwOnFirstOpen;
static Deferred* deferred;

// Keep the real thread pool, module references and DLL teardown. No network.
static HINTERNET WINAPI FakeOpen(LPCWSTR, DWORD, LPCWSTR, LPCWSTR, DWORD)
{
    const int number = ++calls;
    ::SetEvent(entered);
    ::WaitForSingleObject(resumeRequest, 15000); // longer than the host timeout
    if (throwOnFirstOpen && number == 1) throw std::bad_alloc();
    return nullptr;
}

static BOOL WINAPI Submit(PTP_SIMPLE_CALLBACK callback, PVOID data, PTP_CALLBACK_ENVIRON env)
{
    if (rejectSubmit) return FALSE;
    if (deferred) {
        *deferred = {callback, data}; // host will submit after dropping its DLL reference
        return TRUE;
    }
    return ::TrySubmitThreadpoolCallback(callback, data, env);
}

#define WinHttpOpen FakeOpen
#define TrySubmitThreadpoolCallback Submit
#include "../src/update_checker.cpp"
#undef TrySubmitThreadpoolCallback
#undef WinHttpOpen

static update_checker::Status WaitForResult(const update_checker::Checker& checker)
{
    const auto end = ::GetTickCount64() + 3000;
    while (checker.GetStatus().Busy() && ::GetTickCount64() < end) ::Sleep(1);
    return checker.GetStatus();
}

extern "C" __declspec(dllexport) int RunCheck(int scenario, HANDLE started, HANDLE resume, Deferred* queue)
{
    using namespace update_checker;
    entered = started;
    resumeRequest = resume;
    deferred = queue;
    throwOnFirstOpen = scenario == Exception;
    Checker checker;
    if (scenario == SubmitFailure) {
        rejectSubmit = true;
        checker.StartCheck(Channel::Release, "1.0.2", "");
        rejectSubmit = false;
        if (checker.GetStatus().state != State::Failed || calls != 0) return 10;
    }
    checker.StartCheck(Channel::Release, "1.0.2", "");
    if (scenario == Queued) return queue->callback && checker.GetStatus().Busy() ? 0 : 18;
    if (::WaitForSingleObject(entered, 3000) != WAIT_OBJECT_0) return 11;
    if (scenario == InFlight) ::ExitProcess(0); // no Stop, no Checker destructor
    if (scenario == Destroy) return 0;          // destructor only
    if (scenario == Stop) {
        checker.Reset();
        checker.StartCheck(Channel::PreRelease, "1.0.2", "");
        checker.Stop();
        checker.Stop();
        checker.StartCheck(Channel::Nightly, "1.0.2", "");
        return checker.GetStatus().state == State::Idle && calls == 1 ? 0 : 12;
    }
    if (scenario == Exception) {
        ::SetEvent(resumeRequest);
        if (WaitForResult(checker).state != State::Failed) return 19;
        checker.StartCheck(Channel::Release, "1.0.2", "");
        if (::WaitForSingleObject(entered, 3000) != WAIT_OBJECT_0 || calls != 2) return 26;
    }
    if (scenario == Retry) {
        checker.Reset();
        if (checker.GetStatus().state != State::Idle) return 13;
        checker.StartCheck(Channel::PreRelease, "1.0.2", "");
        checker.Reset(); // replace the queued request before releasing the first
        checker.StartCheck(Channel::Nightly, "1.0.2", "");
        checker.StartCheck(Channel::Release, "1.0.2", ""); // busy, ignore
        if (calls != 1) return 14;
        ::SetEvent(resumeRequest);
        if (::WaitForSingleObject(entered, 3000) != WAIT_OBJECT_0) return 15;
        auto status = checker.GetStatus();
        if (!status.Busy() || status.channel != Channel::Nightly || calls != 2) return 16;
    }
    ::SetEvent(resumeRequest);
    const auto status = WaitForResult(checker);
    if (status.state != State::Failed || status.error != "WinHttpOpen failed" ||
        status.channel != (scenario == Retry ? Channel::Nightly : Channel::Release)) return 17;
    if (scenario == Finished) ::ExitProcess(0); // completed but never joined in the old DLL
    return 0;
}
#else
static int RunChild(int scenario)
{
    constexpr auto dll = L"update_checker_fixture.dll";
    HMODULE module = ::LoadLibraryW(dll);
    if (!module) return 20;
    using Entry = int (*)(int, HANDLE, HANDLE, Deferred*);
    auto run = reinterpret_cast<Entry>(::GetProcAddress(module, "RunCheck"));
    HANDLE started = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE resume = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!run || !started || !resume) return 21;
    Deferred queue;
    int result = run(scenario, started, resume, scenario == Queued ? &queue : nullptr);
    if (result) return result;
    if (scenario == Finished || scenario == InFlight) return 22; // expected ExitProcess
    if (!::FreeLibrary(module)) return 23;
    if (scenario == Stop || scenario == Destroy || scenario == Queued) {
        if (!::GetModuleHandleW(dll)) return 24; // callback still needs its code
        if (scenario == Queued && !::TrySubmitThreadpoolCallback(queue.callback, queue.data, nullptr)) return 27;
        ::SetEvent(resume);
    }
    const auto end = ::GetTickCount64() + 3000;
    while (::GetModuleHandleW(dll) && ::GetTickCount64() < end) ::Sleep(1);
    if (::GetModuleHandleW(dll)) return 25; // reference leaked
    if (::WaitForSingleObject(started, 0) != WAIT_TIMEOUT) return 28; // unexpected extra request
    ::CloseHandle(started);
    ::CloseHandle(resume);
    return 0;
}

int main(int argc, char** argv)
{
    ::SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    if (argc == 2) return RunChild(std::atoi(argv[1]));
    const char* cases[] = {"finished exit", "in-flight exit", "stop", "destructor", "reset/retry",
                           "submit failure", "unload before callback", "exception/retry"};
    static_assert(sizeof(cases) / sizeof(*cases) == Count);
    wchar_t exe[MAX_PATH];
    DWORD len = ::GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (!len || len == MAX_PATH) return 1;
    int failures = 0;
    for (int i = 0; i < Count; ++i) {
        std::wstring cmd = L"\"" + std::wstring(exe) + L"\" " + std::to_wstring(i);
        STARTUPINFOW si{sizeof(si)};
        PROCESS_INFORMATION pi{};
        if (!::CreateProcessW(exe, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) return 2;
        ::CloseHandle(pi.hThread);
        DWORD code = WAIT_TIMEOUT;
        if (::WaitForSingleObject(pi.hProcess, 8000) == WAIT_OBJECT_0)
            ::GetExitCodeProcess(pi.hProcess, &code);
        else
            ::TerminateProcess(pi.hProcess, WAIT_TIMEOUT);
        ::CloseHandle(pi.hProcess);
        std::printf("  %s  %s (0x%08lx)\n", code ? "FAIL" : "ok", cases[i], code);
        if (code) ++failures;
    }
    return failures ? 1 : 0;
}
#endif
