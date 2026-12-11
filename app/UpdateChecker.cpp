#include "UpdateChecker.h"

#include <vector>

#include <QByteArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QString>

#include <spdlog/spdlog.h>

#include "AppInfo.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winhttp.h>
#pragma comment(lib, "winhttp.lib")

using namespace std;
using namespace std::chrono_literals;

namespace
{
    constexpr auto FirstCheckDelay = 20s;       // let the app (and, after a logon, the network) settle first
    constexpr auto CheckInterval = 24h;
    constexpr auto RetryInterval = 30min;       // after a failed automatic check (e.g. no network yet)
    constexpr auto WakeUpInterval = 1h;         // the wall clock is compared hourly (standby, hibernation)
    constexpr size_t MaxResponseSize = 1024 * 1024;

    // The release page redirects to the latest release (/releases/tag/<tag>), or to /releases if there is none.
    // It isn't rate limited, unlike the API (60 requests an hour per IP address, often shared by many users).
    constexpr const wchar_t* WebHost = L"github.com";
    constexpr const wchar_t* WebPath = L"/nrksu1tan/SonoraPlay/releases/latest";
    constexpr const wchar_t* ApiHost = L"api.github.com";
    constexpr const wchar_t* ApiPath = L"/repos/nrksu1tan/SonoraPlay/releases/latest";
    constexpr const wchar_t* ApiHeaders = L"Accept: application/vnd.github+json\r\nX-GitHub-Api-Version: 2022-11-28\r\n";
    constexpr const wchar_t* UserAgent = L"SonoraPlay";

    bool StartsWithNoCase(const string& text, const string& prefix)
    {
        if (text.size() < prefix.size())
        {
            return false;
        }
        for (size_t i = 0; i < prefix.size(); ++i)
        {
            const char a = text[i];
            const char b = prefix[i];

            if ((a >= 'A' && a <= 'Z' ? a + ('a' - 'A') : a) != (b >= 'A' && b <= 'Z' ? b + ('a' - 'A') : b))
            {
                return false;
            }
        }
        return true;
    }

    vector<int> ParseVersion(string version)
    {
        if (!version.empty() && (version.front() == 'v' || version.front() == 'V'))
        {
            version.erase(0, 1);
        }
        const auto suffix = version.find_first_of("-+ ");

        if (suffix != string::npos)
        {
            version.resize(suffix);
        }
        vector<int> parts;
        int value = 0;
        bool hasDigit = false;

        for (const char c : version)
        {
            if (c >= '0' && c <= '9')
            {
                if (value > 100000000)
                {
                    return {};
                }
                value = value * 10 + (c - '0');
                hasDigit = true;
            }
            else if (c == '.' && hasDigit)
            {
                parts.push_back(value);
                value = 0;
                hasDigit = false;
            }
            else
            {
                return {};
            }
        }
        if (!hasDigit)
        {
            return {};
        }
        parts.push_back(value);
        return parts;
    }
}

UpdateChecker::UpdateChecker(string currentVersion, Callback callback)
    : m_currentVersion{ std::move(currentVersion) }
    , m_callback{ std::move(callback) }
{
    m_thread = thread([this]() { Run(); });
}

UpdateChecker::~UpdateChecker()
{
    Stop();
}

void UpdateChecker::SetAutomatic(bool enabled)
{
    const lock_guard<mutex> guard(m_mtx);

    if (enabled && !m_automatic)
    {
        m_nextAutomaticCheck = chrono::steady_clock::now() + FirstCheckDelay;
    }
    m_automatic = enabled;
    m_cv.notify_all();
}

void UpdateChecker::CheckNow()
{
    const lock_guard<mutex> guard(m_mtx);

    m_manualRequest = true;
    m_cv.notify_all();
}

void UpdateChecker::Stop() noexcept
{
    try
    {
        {
            const lock_guard<mutex> guard(m_mtx);
            m_stop = true;

            if (m_request)
            {
                // cancels a request which is in progress (its WinHTTP calls fail right away)
                ::WinHttpCloseHandle(static_cast<HINTERNET>(m_request));
                m_request = nullptr;
            }
            m_cv.notify_all();
        }
        if (m_thread.joinable())
        {
            m_thread.join();
        }
    }
    catch (...)
    {
    }
}

int UpdateChecker::CompareVersions(const string& a, const string& b)
{
    auto left = ParseVersion(a);
    auto right = ParseVersion(b);
    const size_t count = left.size() > right.size() ? left.size() : right.size();

    left.resize(count, 0);
    right.resize(count, 0);

    for (size_t i = 0; i < count; ++i)
    {
        if (left[i] != right[i])
        {
            return left[i] < right[i] ? -1 : 1;
        }
    }
    return 0;
}

void UpdateChecker::Run() noexcept
{
    try
    {
        unique_lock<mutex> lock(m_mtx);

        while (!m_stop)
        {
            bool manual = false;

            if (m_manualRequest)
            {
                m_manualRequest = false;
                manual = true;
            }
            else if (!(m_automatic && chrono::steady_clock::now() >= m_nextAutomaticCheck))
            {
                if (m_automatic)
                {
                    const auto wait = m_nextAutomaticCheck - chrono::steady_clock::now();
                    m_cv.wait_for(lock, wait < WakeUpInterval ? wait : chrono::duration_cast<chrono::steady_clock::duration>(WakeUpInterval));
                }
                else
                {
                    m_cv.wait(lock);
                }
                continue;
            }
            lock.unlock();

            Result result;

            try
            {
                result = Check(manual);
            }
            catch (const exception& e)
            {
                spdlog::error("update check failed: {}", e.what());
                result.status = Status::Failed;
                result.manual = manual;
            }

            lock.lock();

            if (!manual && m_automatic)
            {
                m_nextAutomaticCheck = chrono::steady_clock::now() +
                    (result.status == Status::Failed ? chrono::duration_cast<chrono::steady_clock::duration>(RetryInterval) :
                        chrono::duration_cast<chrono::steady_clock::duration>(CheckInterval));
            }
            if (m_stop)
            {
                break;
            }
            lock.unlock();

            try
            {
                if (m_callback)
                {
                    m_callback(result);
                }
            }
            catch (...)
            {
            }
            lock.lock();
        }
    }
    catch (...)
    {
        // (no logging: we might be shutting down)
    }
}

UpdateChecker::Result UpdateChecker::Check(bool manual)
{
    Result result;
    result.manual = manual;

    if (CheckReleasePage(result))
    {
        return result;
    }
    // the API as a fallback
    string body;
    string location;
    unsigned long httpStatus = 0;

    if (!Fetch(ApiHost, ApiPath, ApiHeaders, true, body, httpStatus, location))
    {
        spdlog::info("update check: no response");
        result.status = Status::Failed;
        return result;
    }
    if (httpStatus == 404)
    {
        // no release has been published yet
        spdlog::info("update check: no release published yet");
        result.status = Status::NoRelease;
        return result;
    }
    if (httpStatus != 200)
    {
        // e.g. 403/429: rate limit
        spdlog::info("update check: HTTP status {}", httpStatus);
        result.status = Status::Failed;
        return result;
    }
    QJsonParseError error{};
    const QJsonDocument document = QJsonDocument::fromJson(QByteArray(body.data(), static_cast<int>(body.size())), &error);

    if (error.error != QJsonParseError::NoError || !document.isObject())
    {
        spdlog::info("update check: invalid response");
        result.status = Status::Failed;
        return result;
    }
    const QJsonObject release = document.object();

    if (release.value(QStringLiteral("draft")).toBool(false) || release.value(QStringLiteral("prerelease")).toBool(false))
    {
        result.status = Status::UpToDate;
        return result;
    }
    const string tag = release.value(QStringLiteral("tag_name")).toString().trimmed().toStdString();
    const string url = release.value(QStringLiteral("html_url")).toString().toStdString();

    SetLatestRelease(result, tag, url);
    return result;
}

bool UpdateChecker::CheckReleasePage(Result& result)
{
    string body;
    string location;
    unsigned long httpStatus = 0;

    if (!Fetch(WebHost, WebPath, nullptr, false, body, httpStatus, location))
    {
        return false;
    }
    if (httpStatus < 300 || httpStatus >= 400 || location.empty())
    {
        spdlog::debug("update check: release page answered with HTTP status {}", httpStatus);
        return false;
    }
    const string tagPrefix = string(AppInfo::RepositoryUrl) + "/releases/tag/";

    if (StartsWithNoCase(location, tagPrefix))
    {
        string tag = location.substr(tagPrefix.size());
        const auto end = tag.find_first_of("/?#");

        if (end != string::npos)
        {
            tag.resize(end);
        }
        SetLatestRelease(result, tag, location);
        return true;
    }
    const string releasesUrl = string(AppInfo::RepositoryUrl) + "/releases";

    if (location.size() == releasesUrl.size() && StartsWithNoCase(location, releasesUrl))
    {
        spdlog::info("update check: no release published yet");
        result.status = Status::NoRelease;
        return true;
    }
    spdlog::debug("update check: release page redirects to \"{}\"", location);
    return false;
}

void UpdateChecker::SetLatestRelease(Result& result, string tag, const string& url) const
{
    if (ParseVersion(tag).empty())
    {
        spdlog::info("update check: unexpected tag \"{}\"", tag);
        result.status = Status::Failed;
        return;
    }
    if (tag.front() == 'v' || tag.front() == 'V')
    {
        tag.erase(0, 1);
    }
    result.latestVersion = tag;

    // only a page of the project is ever opened
    const string projectPrefix = string(AppInfo::RepositoryUrl) + "/";

    result.releaseUrl = StartsWithNoCase(url, projectPrefix) ? url : string(AppInfo::ReleasesUrl);
    result.status = CompareVersions(result.latestVersion, m_currentVersion) > 0 ? Status::UpdateAvailable : Status::UpToDate;

    spdlog::info("update check: latest release {}, this is {}", result.latestVersion, m_currentVersion);
}

bool UpdateChecker::Fetch(const wchar_t* host, const wchar_t* path, const wchar_t* headers, bool followRedirects,
    string& body, unsigned long& httpStatus, string& location)
{
    return false;   // okzea fork: update checks are disabled
    struct InternetHandle
    {
        HINTERNET handle{ nullptr };

        ~InternetHandle()
        {
            if (handle)
            {
                ::WinHttpCloseHandle(handle);
            }
        }
    };

    InternetHandle session;

#ifdef WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY
    // system proxy settings incl. auto-config (Windows 8.1 and newer)
    session.handle = ::WinHttpOpen(UserAgent, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
#endif
    if (!session.handle)
    {
        session.handle = ::WinHttpOpen(UserAgent, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    }
    if (!session.handle)
    {
        return false;
    }
    // resolve, connect, send, receive [ms]
    ::WinHttpSetTimeouts(session.handle, 10000, 10000, 10000, 20000);

    InternetHandle connection;
    connection.handle = ::WinHttpConnect(session.handle, host, INTERNET_DEFAULT_HTTPS_PORT, 0);

    if (!connection.handle)
    {
        return false;
    }
    HINTERNET request = ::WinHttpOpenRequest(connection.handle, L"GET", path, nullptr,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);

    if (!request)
    {
        return false;
    }
    {
        // Stop() may close the request from now on
        const lock_guard<mutex> guard(m_mtx);

        if (m_stop)
        {
            ::WinHttpCloseHandle(request);
            return false;
        }
        m_request = request;
    }
    struct RequestGuard
    {
        UpdateChecker& checker;

        ~RequestGuard()
        {
            const lock_guard<mutex> guard(checker.m_mtx);

            // (unless Stop() has closed it already)
            if (checker.m_request)
            {
                ::WinHttpCloseHandle(static_cast<HINTERNET>(checker.m_request));
                checker.m_request = nullptr;
            }
        }
    } requestGuard{ *this };

    if (followRedirects)
    {
        // never follow a redirect away from https
        DWORD redirectPolicy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
        ::WinHttpSetOption(request, WINHTTP_OPTION_REDIRECT_POLICY, &redirectPolicy, sizeof(redirectPolicy));
    }
    else
    {
        // the redirect itself is the answer
        DWORD disable = WINHTTP_DISABLE_REDIRECTS;
        ::WinHttpSetOption(request, WINHTTP_OPTION_DISABLE_FEATURE, &disable, sizeof(disable));
    }

    if (!::WinHttpSendRequest(request, headers ? headers : WINHTTP_NO_ADDITIONAL_HEADERS, headers ? static_cast<DWORD>(-1L) : 0,
            WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !::WinHttpReceiveResponse(request, nullptr))
    {
        return false;
    }
    DWORD status = 0;
    DWORD statusSize = sizeof(status);

    if (!::WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
        WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusSize, WINHTTP_NO_HEADER_INDEX))
    {
        return false;
    }
    httpStatus = status;

    if (status >= 300 && status < 400)
    {
        wchar_t buffer[1024]{};
        DWORD bufferSize = sizeof(buffer) - sizeof(buffer[0]);

        if (::WinHttpQueryHeaders(request, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX, buffer, &bufferSize, WINHTTP_NO_HEADER_INDEX))
        {
            // (a URL: ASCII)
            for (const wchar_t* c = buffer; *c; ++c)
            {
                location += *c < 0x80 ? static_cast<char>(*c) : '?';
            }
        }
        // the body of a redirect isn't needed
        return true;
    }

    for (;;)
    {
        DWORD available = 0;

        if (!::WinHttpQueryDataAvailable(request, &available))
        {
            return false;
        }
        if (available == 0)
        {
            break;
        }
        if (body.size() + available > MaxResponseSize)
        {
            return false;
        }
        const size_t offset = body.size();
        body.resize(offset + available);

        DWORD read = 0;

        if (!::WinHttpReadData(request, body.data() + offset, available, &read))
        {
            return false;
        }
        body.resize(offset + read);

        if (read == 0)
        {
            break;
        }
    }
    return true;
}

