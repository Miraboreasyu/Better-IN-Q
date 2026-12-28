#pragma once
// ============================================================================
//  update_checker.h —— 只读更新提示器（不下载 zip/DLL，不替换文件）
//
//  支持三个结构化通道（单次请求 GitHub Releases API）：
//    - Release    : !draft && !prerelease，按 published_at 取最新
//    - PreRelease : !draft && tag_name != "nightly"，按 published_at 取最新
//    - Nightly    : !draft && tag_name == "nightly"，直接比对 target_commitish
//
//  发现新版本后只提示版本号并允许用户点击按钮通过浏览器打开 Release 页面。
// ============================================================================
#include <memory>
#include <string>
#include <vector>

namespace update_checker {

enum class Channel { Release, PreRelease, Nightly };
enum class State { Idle, Checking, UpToDate, UpdateAvailable, Failed };

struct ReleaseInfo {
    std::string tag;
    std::string name;
    std::string htmlUrl;
    std::string publishedAt;
    std::string targetCommitish;
    bool draft = false;
    bool prerelease = false;
};

struct ParsedVersion {
    int major = 0;
    int minor = 0;
    int patch = 0;
    bool isPre = false;
    std::string preLabel;  // e.g. "a", "b", "beta", "rc"
    int preNum = 0;
    bool valid = false;
};

struct Status {
    State state = State::Idle;
    Channel channel = Channel::Release;
    std::string latestVersion;  // tag or short sha for nightly
    std::string latestUrl;      // validated GitHub releases URL
    std::string latestCommit;   // 7-char short sha for nightly
    bool isPrerelease = false;
    bool unknownLocalCommit = false;
    int httpCode = 0;
    std::string error;

    bool Busy() const { return state == State::Checking; }
};

Channel ParseChannel(const std::string& s);
const char* ChannelName(Channel ch);
const wchar_t* ApiPathForChannel(Channel ch);

bool ParseReleasesJson(const std::string& json, std::vector<ReleaseInfo>& out);
bool SelectReleaseForChannel(const std::vector<ReleaseInfo>& releases, Channel ch, ReleaseInfo& out);
bool ParseVersion(const std::string& s, ParsedVersion& out);
int CompareVersion(const ParsedVersion& a, const ParsedVersion& b);
bool IsAllowedReleaseUrl(const std::string& url);
Status Evaluate(const std::string& json, Channel ch,
                const std::string& currentVersion,
                const std::string& currentCommit);

struct SharedState;

// Owned by the plugin's Worker, never by a DLL static destructor. Reset and
// Stop discard results without waiting for WinHTTP. Only Reset allows a retry.
class Checker {
public:
    Checker();
    ~Checker() noexcept;
    Checker(const Checker&) = delete;
    Checker& operator=(const Checker&) = delete;
    Checker(Checker&&) = delete;
    Checker& operator=(Checker&&) = delete;

    void StartCheck(Channel ch, const std::string& currentVersion, const std::string& currentCommit);
    void Reset() noexcept;
    Status GetStatus() const;
    void Stop() noexcept;

private:
    std::shared_ptr<SharedState> state_;
};

bool OpenReleaseUrl(const std::string& url);

} // namespace update_checker
