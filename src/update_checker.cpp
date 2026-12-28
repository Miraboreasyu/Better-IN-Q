#include "update_checker.h"

#include <windows.h>
#include <shellapi.h>
#include <winhttp.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <optional>
#include <type_traits>
#include <utility>

namespace update_checker {

struct SharedState {
    struct Request {
        Channel channel = Channel::Release;
        std::string version;
        std::string commit;
    };

    SRWLOCK mutex = SRWLOCK_INIT;
    Status status;
    bool active = false; // One queued/running callback drains pending requests.
    bool stopped = false;
    std::optional<Request> pending;
    std::atomic<bool> cancelled{false};
};

namespace {

const wchar_t* const kApiHost = L"api.github.com";
const wchar_t* const kApiLatestPath = L"/repos/Miraboreasyu/Better-IN-Q/releases/latest";
const wchar_t* const kApiNightlyPath = L"/repos/Miraboreasyu/Better-IN-Q/releases/tags/nightly";
const wchar_t* const kApiListPath = L"/repos/Miraboreasyu/Better-IN-Q/releases?per_page=15";
const char* const kAllowedPrefix = "https://github.com/Miraboreasyu/Better-IN-Q/releases/";
constexpr std::size_t kMaxJsonBytes = 2u << 20;
constexpr DWORD kTimeoutMs = 5000;

static_assert(std::is_nothrow_move_constructible<SharedState::Request>::value);
static_assert(std::is_nothrow_move_assignable<SharedState::Request>::value);
static_assert(std::is_nothrow_default_constructible<Status>::value);
static_assert(std::is_nothrow_move_assignable<Status>::value);

class StateLock {
public:
    explicit StateLock(SRWLOCK& mutex) noexcept : mutex_(mutex) { ::AcquireSRWLockExclusive(&mutex_); }
    ~StateLock() noexcept { ::ReleaseSRWLockExclusive(&mutex_); }
    StateLock(const StateLock&) = delete;
    StateLock& operator=(const StateLock&) = delete;

private:
    SRWLOCK& mutex_;
};

class HttpHandle {
public:
    explicit HttpHandle(HINTERNET handle) noexcept : handle_(handle) {}
    ~HttpHandle() noexcept { if (handle_) ::WinHttpCloseHandle(handle_); }
    HttpHandle(const HttpHandle&) = delete;
    HttpHandle& operator=(const HttpHandle&) = delete;
    operator HINTERNET() const noexcept { return handle_; }

private:
    HINTERNET handle_;
};

// Minimal read-only JSON parser tailored to GitHub Releases API responses.
struct Json {
    char type = 0; // 'o' object, 'a' array, 's' string, 'v' primitive
    std::string str;
    std::vector<std::string> keys;
    std::vector<Json> items;

    const Json* Find(const char* key) const
    {
        for (std::size_t i = 0; i < keys.size(); ++i)
            if (keys[i] == key) return &items[i];
        return nullptr;
    }
    std::string Text(const char* key) const
    {
        const Json* j = Find(key);
        return (j && j->type == 's') ? j->str : std::string();
    }
    bool Bool(const char* key, bool def = false) const
    {
        const Json* j = Find(key);
        if (!j || j->type != 'v') return def;
        if (j->str == "true") return true;
        if (j->str == "false") return false;
        return def;
    }
};

struct JsonReader {
    const char* p = nullptr;
    const char* end = nullptr;

    void Space()
    {
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) ++p;
    }
    bool Eat(char c)
    {
        Space();
        if (p >= end || *p != c) return false;
        ++p;
        return true;
    }
    bool ParseString(std::string& out)
    {
        if (!Eat('"')) return false;
        while (p < end && *p != '"') {
            if (*p != '\\') { out += *p++; continue; }
            if (++p >= end) return false;
            const char c = *p++;
            if (c == 'u') {
                if (end - p < 4) return false;
                unsigned u = 0;
                for (int i = 0; i < 4; ++i, ++p) {
                    const char h = *p;
                    if (h >= '0' && h <= '9') u = (u << 4) | unsigned(h - '0');
                    else if (h >= 'a' && h <= 'f') u = (u << 4) | unsigned(h - 'a' + 10);
                    else if (h >= 'A' && h <= 'F') u = (u << 4) | unsigned(h - 'A' + 10);
                    else return false;
                }
                if (u < 0x80) out += static_cast<char>(u);
                else if (u < 0x800) {
                    out += static_cast<char>(0xC0 | (u >> 6));
                    out += static_cast<char>(0x80 | (u & 0x3F));
                } else {
                    out += static_cast<char>(0xE0 | (u >> 12));
                    out += static_cast<char>(0x80 | ((u >> 6) & 0x3F));
                    out += static_cast<char>(0x80 | (u & 0x3F));
                }
            } else {
                out += c == 'n' ? '\n' : c == 't' ? '\t' : c == 'r' ? '\r' : c == 'b' ? '\b' : c == 'f' ? '\f' : c;
            }
        }
        return p < end && *p++ == '"';
    }
    bool ParseValue(Json& out, int depth = 0)
    {
        Space();
        if (p >= end || depth > 32) return false;
        if (*p == '"') { out.type = 's'; return ParseString(out.str); }
        if (*p == '{' || *p == '[') {
            const bool obj = *p++ == '{';
            const char close = obj ? '}' : ']';
            out.type = obj ? 'o' : 'a';
            if (Eat(close)) return true;
            do {
                if (obj) {
                    out.keys.emplace_back();
                    if (!ParseString(out.keys.back()) || !Eat(':')) return false;
                }
                out.items.emplace_back();
                if (!ParseValue(out.items.back(), depth + 1)) return false;
            } while (Eat(','));
            return Eat(close);
        }
        out.type = 'v';
        while (p < end && !std::strchr(",]} \t\r\n", *p)) out.str += *p++;
        return !out.str.empty();
    }
};

std::string ToLowerAscii(std::string s)
{
    for (char& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return s;
}

bool IsHexString(const std::string& s)
{
    if (s.empty()) return false;
    for (char ch : s)
        if (!std::isxdigit(static_cast<unsigned char>(ch))) return false;
    return true;
}

bool FetchReleasesJson(Channel ch, const std::atomic<bool>& cancelled,
                       std::string& outBody, int& outHttp, std::string& outErr)
{
    outBody.clear();
    outHttp = 0;
    outErr.clear();
    auto isCancelled = [&]() noexcept { return cancelled.load(std::memory_order_acquire); };

    if (isCancelled()) return false;
    HttpHandle sess(::WinHttpOpen(L"Better-IN-Q-UpdateChecker/1.0",
                                  WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                  WINHTTP_NO_PROXY_NAME,
                                  WINHTTP_NO_PROXY_BYPASS, 0));
    if (isCancelled()) return false;
    if (!sess) { outErr = "WinHttpOpen failed"; return false; }
    ::WinHttpSetTimeouts(sess, kTimeoutMs, kTimeoutMs, kTimeoutMs, kTimeoutMs);
    if (isCancelled()) return false;

    HttpHandle conn(::WinHttpConnect(sess, kApiHost, INTERNET_DEFAULT_HTTPS_PORT, 0));
    if (isCancelled()) return false;
    if (!conn) { outErr = "WinHttpConnect failed"; return false; }
    HttpHandle req(::WinHttpOpenRequest(conn, L"GET", ApiPathForChannel(ch), nullptr,
                                       WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                       WINHTTP_FLAG_SECURE));
    if (isCancelled()) return false;
    if (!req) { outErr = "WinHttpOpenRequest failed"; return false; }

    const wchar_t* headers = L"Accept: application/vnd.github+json\r\nX-GitHub-Api-Version: 2022-11-28\r\n";
    BOOL ok = ::WinHttpSendRequest(req, headers, static_cast<DWORD>(-1L),
                                   WINHTTP_NO_REQUEST_DATA, 0, 0, 0);
    if (isCancelled()) return false;
    if (ok) {
        ok = ::WinHttpReceiveResponse(req, nullptr);
        if (isCancelled()) return false;
    }
    if (ok) {
        DWORD status = 0, statusSize = sizeof(status);
        if (::WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                  WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusSize,
                                  WINHTTP_NO_HEADER_INDEX)) {
            outHttp = static_cast<int>(status);
        }
        if (isCancelled()) return false;
        if (outHttp == 200) {
            for (;;) {
                if (isCancelled()) return false;
                DWORD avail = 0;
                ok = ::WinHttpQueryDataAvailable(req, &avail);
                if (isCancelled()) return false;
                if (!ok) { outErr = "read failed"; break; }
                if (avail == 0) break;
                if (outBody.size() + avail > kMaxJsonBytes) { ok = FALSE; outErr = "response too large"; break; }
                const std::size_t old = outBody.size();
                outBody.resize(old + avail);
                DWORD read = 0;
                if (isCancelled()) return false;
                ok = ::WinHttpReadData(req, &outBody[old], avail, &read);
                if (isCancelled()) return false;
                if (!ok) { outErr = "read failed"; break; }
                outBody.resize(old + read);
            }
        } else {
            ok = FALSE;
            outErr = outHttp ? ("HTTP " + std::to_string(outHttp)) : "no status";
        }
    } else {
        outErr = "network error";
    }

    return !isCancelled() && ok != FALSE;
}

struct CallbackContext {
    std::shared_ptr<SharedState> state;
    HMODULE module = nullptr;
};

void CALLBACK CheckCallback(PTP_CALLBACK_INSTANCE instance, void* parameter) noexcept
{
    std::unique_ptr<CallbackContext> context(static_cast<CallbackContext*>(parameter));
    ::FreeLibraryWhenCallbackReturns(instance, context->module);
    const auto state = std::move(context->state);
    context.reset();
    for (;;) {
        try {
            SharedState::Request request;
            {
                StateLock lock(state->mutex);
                if (!state->pending) {
                    state->active = false;
                    return;
                }
                request = std::move(*state->pending);
                state->pending.reset();
                // Only the consumer may clear this bit. A retry queued by
                // StartCheck must not make a cancelled result publishable again.
                state->cancelled.store(false, std::memory_order_release);
            }
            std::string body, err;
            int http = 0;
            Status next;
            if (!FetchReleasesJson(request.channel, state->cancelled, body, http, err)) {
                next.state = State::Failed;
                next.channel = request.channel;
                next.error = std::move(err);
            } else {
                if (state->cancelled.load(std::memory_order_acquire)) continue;
                next = Evaluate(body, request.channel, request.version, request.commit);
            }
            next.httpCode = http;
            StateLock lock(state->mutex);
            if (!state->stopped && !state->cancelled.load(std::memory_order_acquire))
                state->status = std::move(next);
        } catch (...) {
            StateLock lock(state->mutex);
            if (!state->stopped && !state->cancelled.load(std::memory_order_acquire)) {
                state->status.state = State::Failed;
                state->status.error.clear();
            }
        }
    }
}

} // namespace

Channel ParseChannel(const std::string& s)
{
    const std::string low = ToLowerAscii(s);
    if (low == "prerelease" || low == "pre-release" || low == "pre" || low == "beta")
        return Channel::PreRelease;
    if (low == "nightly")
        return Channel::Nightly;
    return Channel::Release;
}

const char* ChannelName(Channel ch)
{
    switch (ch) {
    case Channel::PreRelease: return "prerelease";
    case Channel::Nightly:    return "nightly";
    default:                  return "release";
    }
}

const wchar_t* ApiPathForChannel(Channel ch)
{
    switch (ch) {
    case Channel::Release: return kApiLatestPath;
    case Channel::Nightly: return kApiNightlyPath;
    default:               return kApiListPath;
    }
}

bool ParseReleasesJson(const std::string& json, std::vector<ReleaseInfo>& out)
{
    out.clear();
    Json root;
    JsonReader r{json.data(), json.data() + json.size()};
    if (!r.ParseValue(root) || (root.type != 'a' && root.type != 'o')) return false;
    r.Space();
    if (r.p != r.end) return false;
    auto pushItem = [&](const Json& item) {
        if (item.type != 'o') return;
        ReleaseInfo info;
        info.tag = item.Text("tag_name");
        info.name = item.Text("name");
        info.htmlUrl = item.Text("html_url");
        info.publishedAt = item.Text("published_at");
        info.targetCommitish = item.Text("target_commitish");
        info.draft = item.Bool("draft", false);
        info.prerelease = item.Bool("prerelease", false);
        if (!info.tag.empty()) out.push_back(std::move(info));
    };
    if (root.type == 'o') pushItem(root);
    else for (const Json& item : root.items) pushItem(item);
    return true;
}

bool SelectReleaseForChannel(const std::vector<ReleaseInfo>& releases, Channel ch, ReleaseInfo& out)
{
    bool found = false;
    for (const ReleaseInfo& info : releases) {
        if (info.draft) continue;
        const bool isNightly = (ToLowerAscii(info.tag) == "nightly");
        bool match = false;
        if (ch == Channel::Release)         match = !info.prerelease && !isNightly;
        else if (ch == Channel::PreRelease) match = !isNightly;
        else                                match = isNightly;
        if (!match) continue;
        if (!found || info.publishedAt > out.publishedAt) {
            out = info;
            found = true;
        }
    }
    return found;
}

bool ParseVersion(const std::string& s, ParsedVersion& out)
{
    out = {};
    std::size_t i = 0;
    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
    if (i < s.size() && (s[i] == 'v' || s[i] == 'V')) ++i;
    auto readInt = [&](int& val) -> bool {
        if (i >= s.size() || !std::isdigit(static_cast<unsigned char>(s[i]))) return false;
        long v = 0;
        while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) {
            v = v * 10 + (s[i] - '0');
            if (v > 1000000) return false;
            ++i;
        }
        val = static_cast<int>(v);
        return true;
    };
    if (!readInt(out.major)) return false;
    if (i >= s.size() || s[i] != '.') return false;
    ++i;
    if (!readInt(out.minor)) return false;
    if (i < s.size() && s[i] == '.') {
        ++i;
        if (!readInt(out.patch)) return false;
    }
    if (i < s.size()) {
        if (s[i] == '-' || s[i] == '_') ++i;
        std::string label;
        while (i < s.size() && std::isalpha(static_cast<unsigned char>(s[i])))
            label += static_cast<char>(std::tolower(static_cast<unsigned char>(s[i++])));
        if (!label.empty()) {
            out.isPre = true;
            // Normalize short aliases ("b" == "beta", "a" == "alpha") for natural sorting.
            if (label == "a") out.preLabel = "alpha";
            else if (label == "b") out.preLabel = "beta";
            else out.preLabel = label;
            if (i < s.size() && (s[i] == '.' || s[i] == '-' || s[i] == '_')) ++i;
            int n = 0;
            if (readInt(n)) out.preNum = n;
        }
    }
    out.valid = true;
    return true;
}

int CompareVersion(const ParsedVersion& a, const ParsedVersion& b)
{
    if (a.major != b.major) return a.major < b.major ? -1 : 1;
    if (a.minor != b.minor) return a.minor < b.minor ? -1 : 1;
    if (a.patch != b.patch) return a.patch < b.patch ? -1 : 1;
    if (a.isPre != b.isPre) return a.isPre ? -1 : 1; // release > pre-release
    if (!a.isPre) return 0;
    if (a.preLabel != b.preLabel) return a.preLabel < b.preLabel ? -1 : 1;
    if (a.preNum != b.preNum) return a.preNum < b.preNum ? -1 : 1;
    return 0;
}

bool IsAllowedReleaseUrl(const std::string& url)
{
    const std::size_t n = std::strlen(kAllowedPrefix);
    return url.size() >= n && url.compare(0, n, kAllowedPrefix) == 0;
}

Status Evaluate(const std::string& json, Channel ch,
                const std::string& currentVersion,
                const std::string& currentCommit)
{
    Status st;
    st.channel = ch;
    std::vector<ReleaseInfo> releases;
    if (!ParseReleasesJson(json, releases)) {
        st.state = State::Failed;
        st.error = "invalid json";
        return st;
    }
    ReleaseInfo picked;
    if (!SelectReleaseForChannel(releases, ch, picked)) {
        st.state = State::Failed;
        st.error = "no release for channel";
        return st;
    }
    if (!IsAllowedReleaseUrl(picked.htmlUrl)) {
        st.state = State::Failed;
        st.error = "unexpected url";
        return st;
    }
    st.latestUrl = picked.htmlUrl;
    st.isPrerelease = picked.prerelease;

    if (ch == Channel::Nightly) {
        const std::string remoteSha = ToLowerAscii(picked.targetCommitish);
        const std::string localSha = ToLowerAscii(currentCommit);
        st.latestCommit = remoteSha.size() >= 7 ? remoteSha.substr(0, 7) : remoteSha;
        st.latestVersion = st.latestCommit.empty() ? picked.tag : ("nightly (" + st.latestCommit + ")");
        if (!IsHexString(remoteSha) || remoteSha.size() < 7) {
            st.state = State::Failed;
            st.error = "missing nightly commit";
            return st;
        }
        if (!IsHexString(localSha) || localSha.size() < 7) {
            st.state = State::UpToDate;
            st.unknownLocalCommit = true;
            return st;
        }
        const std::size_t cmpLen = (std::min)(remoteSha.size(), localSha.size());
        const bool same = remoteSha.compare(0, cmpLen, localSha, 0, cmpLen) == 0;
        st.state = same ? State::UpToDate : State::UpdateAvailable;
        return st;
    }

    st.latestVersion = picked.tag;
    ParsedVersion cur{}, lat{};
    if (!ParseVersion(currentVersion, cur) || !ParseVersion(picked.tag, lat)) {
        st.state = State::Failed;
        st.error = "invalid version";
        return st;
    }
    st.state = (CompareVersion(lat, cur) > 0) ? State::UpdateAvailable : State::UpToDate;
    return st;
}

Checker::Checker() : state_(std::make_shared<SharedState>()) {}

Checker::~Checker() noexcept
{
    Stop();
}

void Checker::StartCheck(Channel ch, const std::string& currentVersion, const std::string& currentCommit)
{
    try {
        SharedState::Request request{ch, currentVersion, currentCommit};
        StateLock lock(state_->mutex);
        if (state_->stopped || state_->status.Busy()) return;
        state_->status = {};
        state_->status.state = State::Checking;
        state_->status.channel = ch;
        state_->pending.emplace(std::move(request));
        if (state_->active) return;
        state_->active = true;
    } catch (...) {
        StateLock lock(state_->mutex);
        if (!state_->stopped && !state_->status.Busy()) {
            state_->status = {};
            state_->status.state = State::Failed;
            state_->status.channel = ch;
        }
        return;
    }
    auto rollback = [&]() noexcept {
        StateLock lock(state_->mutex);
        state_->active = false;
        state_->pending.reset();
        if (!state_->stopped && state_->status.Busy()) {
            state_->status.state = State::Failed;
            state_->status.error.clear();
        }
    };
    std::unique_ptr<CallbackContext> context;
    try {
        context = std::make_unique<CallbackContext>();
        context->state = state_;
    } catch (...) {
        rollback();
        return;
    }
    // Keep the DLL loaded even while the callback is still queued. On success
    // the pool releases this reference after all callback locals are gone.
    HMODULE module = nullptr;
    if (!::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                             reinterpret_cast<LPCWSTR>(&CheckCallback), &module)) {
        rollback();
        return;
    }
    context->module = module;
    CallbackContext* submitted = context.release();
    if (::TrySubmitThreadpoolCallback(CheckCallback, submitted, nullptr)) return;
    delete submitted; // Failed submission never transfers ownership.
    rollback();
    ::FreeLibrary(module);
}

Status Checker::GetStatus() const
{
    StateLock lock(state_->mutex);
    return state_->status;
}

void Checker::Reset() noexcept
{
    StateLock lock(state_->mutex);
    state_->cancelled.store(true, std::memory_order_release);
    state_->pending.reset();
    state_->status = {};
}

void Checker::Stop() noexcept
{
    StateLock lock(state_->mutex);
    state_->stopped = true;
    state_->cancelled.store(true, std::memory_order_release);
    state_->pending.reset();
    state_->status = {};
}

bool OpenReleaseUrl(const std::string& url)
{
    if (!IsAllowedReleaseUrl(url)) return false;
    int len = ::MultiByteToWideChar(CP_UTF8, 0, url.c_str(), -1, nullptr, 0);
    if (len <= 0) return false;
    std::wstring wurl(static_cast<std::size_t>(len), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, url.c_str(), -1, &wurl[0], len);
    const INT_PTR rc = reinterpret_cast<INT_PTR>(
        ::ShellExecuteW(nullptr, L"open", wurl.c_str(), nullptr, nullptr, SW_SHOWNORMAL));
    return rc > 32;
}

} // namespace update_checker
