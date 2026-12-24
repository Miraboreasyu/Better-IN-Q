// Unit tests for the read-only GitHub Releases update notifier.
#include "update_checker.h"

#include <cstdio>
#include <string>
#include <vector>

static int g_fail = 0;
#define CHECK(cond, label) do { \
    if (cond) std::printf("  ok   %s\n", label); \
    else { std::printf("  FAIL %s\n", label); ++g_fail; } \
} while (0)

int main()
{
    using namespace update_checker;

    const std::string sampleJson = R"JSON([
      {"draft":true,"name":"Draft","prerelease":false,"published_at":"2026-12-30T00:00:00Z","tag_name":"v9.9.9","target_commitish":"main","html_url":"https://github.com/Miraboreasyu/Better-IN-Q/releases/tag/v9.9.9"},
      {"draft":false,"name":"Better-IN-Q v1.0.0b","prerelease":true,"published_at":"2026-12-24T07:38:16Z","tag_name":"v1.0.0b","target_commitish":"main","html_url":"https://github.com/Miraboreasyu/Better-IN-Q/releases/tag/v1.0.0b"},
      {"draft":false,"name":"Better-IN-Q v0.7.7","prerelease":false,"published_at":"2026-12-24T06:07:47Z","tag_name":"v0.7.7","target_commitish":"main","html_url":"https://github.com/Miraboreasyu/Better-IN-Q/releases/tag/v0.7.7"},
      {"draft":false,"name":"Better-IN-Q Nightly (fc01acf)","prerelease":true,"published_at":"2026-12-24T07:39:27Z","tag_name":"nightly","target_commitish":"fc01acffc5bffd136eb050c742e610674f5ac747","html_url":"https://github.com/Miraboreasyu/Better-IN-Q/releases/tag/nightly"},
      {"draft":false,"name":"Better-IN-Q v0.7.6","prerelease":false,"published_at":"2026-12-22T00:48:54Z","tag_name":"v0.7.6","target_commitish":"main","html_url":"https://github.com/Miraboreasyu/Better-IN-Q/releases/tag/v0.7.6"}
    ])JSON";

    std::vector<ReleaseInfo> parsed;
    CHECK(ParseReleasesJson(sampleJson, parsed) && parsed.size() == 5, "parses all 5 releases");

    ReleaseInfo r{};
    CHECK(SelectReleaseForChannel(parsed, Channel::Release, r) && r.tag == "v0.7.7",
          "release channel picks latest non-draft non-prerelease");
    CHECK(SelectReleaseForChannel(parsed, Channel::PreRelease, r) && r.tag == "v1.0.0b",
          "prerelease channel picks latest non-draft non-nightly (ignores draft and nightly)");
    CHECK(SelectReleaseForChannel(parsed, Channel::Nightly, r) && r.tag == "nightly" &&
              r.targetCommitish.rfind("fc01acf", 0) == 0,
          "nightly channel picks nightly tag with structured target_commitish");

    // Version comparison (including beta suffix vs stable)
    ParsedVersion a{}, b{};
    CHECK(ParseVersion("0.7.6", a) && ParseVersion("v0.7.7", b) && CompareVersion(a, b) < 0,
          "0.7.6 < v0.7.7");
    CHECK(ParseVersion("1.0.0b", a) && ParseVersion("1.0.0", b) && CompareVersion(a, b) < 0,
          "1.0.0b < 1.0.0");
    CHECK(ParseVersion("1.0.0a", a) && ParseVersion("1.0.0b", b) && CompareVersion(a, b) < 0,
          "1.0.0a < 1.0.0b");
    CHECK(ParseVersion("1.0.0b", a) && ParseVersion("1.0.0-beta.1", b) && CompareVersion(a, b) < 0,
          "1.0.0b < 1.0.0-beta.1");
    CHECK(ParseVersion("0.7.7", a) && ParseVersion("1.0.0b", b) && CompareVersion(a, b) < 0,
          "0.7.7 < 1.0.0b");

    // Evaluate across all 3 channels
    Status s = Evaluate(sampleJson, Channel::Release, "0.7.6", "");
    CHECK(s.state == State::UpdateAvailable && s.latestVersion == "v0.7.7",
          "release channel flags update 0.7.6 -> v0.7.7");
    s = Evaluate(sampleJson, Channel::Release, "1.0.0b", "");
    CHECK(s.state == State::UpToDate && s.latestVersion == "v0.7.7",
          "release channel does not suggest downgrade from 1.0.0b to v0.7.7");
    s = Evaluate(sampleJson, Channel::PreRelease, "0.7.7", "");
    CHECK(s.state == State::UpdateAvailable && s.latestVersion == "v1.0.0b" && s.isPrerelease,
          "prerelease channel flags update 0.7.7 -> v1.0.0b");
    s = Evaluate(sampleJson, Channel::PreRelease, "1.0.0b", "");
    CHECK(s.state == State::UpToDate && s.latestVersion == "v1.0.0b",
          "prerelease channel is up to date on 1.0.0b");
    s = Evaluate(sampleJson, Channel::Nightly, "1.0.0b", "fc01acf");
    CHECK(s.state == State::UpToDate && s.latestCommit == "fc01acf",
          "nightly channel matches 7-char short sha");
    s = Evaluate(sampleJson, Channel::Nightly, "1.0.0b", "deadbeef");
    CHECK(s.state == State::UpdateAvailable && s.latestCommit == "fc01acf",
          "nightly channel flags update when sha differs");
    s = Evaluate(sampleJson, Channel::Nightly, "1.0.0b", "");
    CHECK(s.state == State::UpToDate && s.unknownLocalCommit && s.latestCommit == "fc01acf",
          "nightly channel does not false-alarm when local commit sha is empty");

    // URL validation
    CHECK(IsAllowedReleaseUrl("https://github.com/Miraboreasyu/Better-IN-Q/releases/tag/v1.0.0b"),
          "allows repo release URL");
    CHECK(!IsAllowedReleaseUrl("https://evil.example/Miraboreasyu/Better-IN-Q/releases/tag/v1.0.0b"),
          "rejects untrusted host");
    const std::string badUrlJson = R"JSON([
      {"draft":false,"name":"Bad","prerelease":false,"published_at":"2026-12-24T06:07:47Z","tag_name":"v2.0.0","target_commitish":"main","html_url":"https://evil.example/x"}
    ])JSON";
    CHECK(Evaluate(badUrlJson, Channel::Release, "1.0.0", "").state == State::Failed,
          "rejects release with untrusted html_url");

    // Direct endpoint mapping prevents Release/Nightly from ever falling off pagination.
    CHECK(std::wstring(ApiPathForChannel(Channel::Release)) == L"/repos/Miraboreasyu/Better-IN-Q/releases/latest",
          "release channel uses /releases/latest");
    CHECK(std::wstring(ApiPathForChannel(Channel::Nightly)) == L"/repos/Miraboreasyu/Better-IN-Q/releases/tags/nightly",
          "nightly channel uses /releases/tags/nightly");
    CHECK(std::wstring(ApiPathForChannel(Channel::PreRelease)) == L"/repos/Miraboreasyu/Better-IN-Q/releases?per_page=15",
          "prerelease channel uses /releases?per_page=15");

    // Single-object responses from /releases/latest and /releases/tags/nightly
    const std::string singleLatest = R"JSON({"draft":false,"name":"Better-IN-Q v1.0.1","prerelease":false,"published_at":"2026-12-24T09:15:00Z","tag_name":"v1.0.1","target_commitish":"main","html_url":"https://github.com/Miraboreasyu/Better-IN-Q/releases/tag/v1.0.1"})JSON";
    s = Evaluate(singleLatest, Channel::Release, "1.0.0", "");
    CHECK(s.state == State::UpdateAvailable && s.latestVersion == "v1.0.1",
          "evaluates single-object /releases/latest payload");
    const std::string singleNightly = R"JSON({"draft":false,"name":"Better-IN-Q Nightly (abcdef1)","prerelease":true,"published_at":"2026-12-24T09:15:00Z","tag_name":"nightly","target_commitish":"abcdef1234567890abcdef1234567890abcdef12","html_url":"https://github.com/Miraboreasyu/Better-IN-Q/releases/tag/nightly"})JSON";
    s = Evaluate(singleNightly, Channel::Nightly, "1.0.1", "aab6851");
    CHECK(s.state == State::UpdateAvailable && s.latestCommit == "abcdef1",
          "evaluates single-object /releases/tags/nightly payload");

    // Channel parsing
    CHECK(ParseChannel("nightly") == Channel::Nightly &&
              ParseChannel("prerelease") == Channel::PreRelease &&
              ParseChannel("release") == Channel::Release &&
              ParseChannel("bogus") == Channel::Release,
          "channel parser handles valid and fallback values");

    std::printf("update_checker_test: %d failure(s)\n", g_fail);
    return g_fail ? 1 : 0;
}
