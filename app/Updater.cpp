#include "Updater.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QString>

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <vector>

#include "AppInfo.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>
#include <softpub.h>
#include <wincrypt.h>
#include <winhttp.h>
#include <wintrust.h>

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "wintrust.lib")
#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "version.lib")

using namespace std;

namespace
{
    constexpr const wchar_t* UserAgent = L"SonoraPlay";
    constexpr const wchar_t* ReleaseDownloadPath = L"/nrksu1tan/SonoraPlay/releases/download/v";
    constexpr const char* ExeName = "SonoraPlay.exe";
    constexpr size_t MaxChecksumsSize = 64 * 1024;
    constexpr size_t MaxPackageSize = 300 * 1024 * 1024;
    constexpr int MaxRedirects = 6;

    struct InternetHandle
    {
        HINTERNET handle{ nullptr };

        InternetHandle() = default;
        InternetHandle(const InternetHandle&) = delete;
        InternetHandle& operator=(const InternetHandle&) = delete;

        ~InternetHandle()
        {
            if (handle)
            {
                ::WinHttpCloseHandle(handle);
            }
        }
    };

    wstring ToWide(const string& text)
    {
        return QString::fromStdString(text).toStdWString();
    }

    string ToLower(string text)
    {
        std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return text;
    }

    bool EndsWithNoCase(const wstring& text, const wstring& suffix)
    {
        if (text.size() < suffix.size())
        {
            return false;
        }
        return ::CompareStringOrdinal(text.c_str() + (text.size() - suffix.size()), static_cast<int>(suffix.size()),
            suffix.c_str(), static_cast<int>(suffix.size()), TRUE) == CSTR_EQUAL;
    }

    // the version without a suffix: "1.3.0-beta.1" -> "1.3.0" (the exe's version resource has no suffix)
    string BaseVersion(const string& version)
    {
        const auto suffix = version.find('-');
        return suffix == string::npos ? version : version.substr(0, suffix);
    }

    // a string of the version resource ("ProductName", "ProductVersion")
    wstring VersionString(const wstring& path, const wchar_t* name)
    {
        DWORD handle = 0;
        const DWORD size = ::GetFileVersionInfoSizeW(path.c_str(), &handle);

        if (size == 0)
        {
            return {};
        }
        vector<unsigned char> data(size);

        if (!::GetFileVersionInfoW(path.c_str(), 0, size, data.data()))
        {
            return {};
        }
        struct Translation
        {
            WORD language;
            WORD codePage;
        };
        Translation* translations = nullptr;
        UINT translationsSize = 0;

        if (!::VerQueryValueW(data.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<void**>(&translations), &translationsSize) ||
            translationsSize < sizeof(Translation))
        {
            return {};
        }
        wchar_t key[128]{};
        swprintf_s(key, L"\\StringFileInfo\\%04x%04x\\%s", translations[0].language, translations[0].codePage, name);

        wchar_t* value = nullptr;
        UINT valueSize = 0;

        if (!::VerQueryValueW(data.data(), key, reinterpret_cast<void**>(&value), &valueSize) || !value || valueSize == 0)
        {
            return {};
        }
        return wstring(value);
    }

    bool RunHidden(const wstring& application, wstring commandLine, DWORD timeoutMs, DWORD& exitCode)
    {
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION process{};

        if (!::CreateProcessW(application.c_str(), commandLine.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
            nullptr, nullptr, &startup, &process))
        {
            return false;
        }
        ::CloseHandle(process.hThread);
        const DWORD wait = ::WaitForSingleObject(process.hProcess, timeoutMs);

        if (wait != WAIT_OBJECT_0)
        {
            ::TerminateProcess(process.hProcess, 1);
            ::CloseHandle(process.hProcess);
            return false;
        }
        const bool ok = ::GetExitCodeProcess(process.hProcess, &exitCode) != FALSE;
        ::CloseHandle(process.hProcess);
        return ok;
    }
}

Updater::Updater(Progress progress, Done done)
    : m_progress{ std::move(progress) }
    , m_done{ std::move(done) }
{
}

Updater::~Updater()
{
    Cancel();
}

bool Updater::Download(const string& version, Kind kind)
{
    return false;   // okzea fork: self-update is disabled
    if (!IsValidVersion(version))
    {
        spdlog::warn("update: refusing the version \"{}\"", version);
        return false;
    }
    if (m_busy.exchange(true))
    {
        return false;
    }
    if (m_thread.joinable())
    {
        m_thread.join();
    }
    {
        const lock_guard<mutex> guard(m_mtx);
        m_version = version;
    }
    m_cancel = false;
    m_thread = thread([this, version, kind]() { Run(version, kind); });
    return true;
}

string Updater::Version() const
{
    const lock_guard<mutex> guard(m_mtx);
    return m_version;
}

bool Updater::IsBusy() const noexcept
{
    return m_busy;
}

void Updater::Cancel() noexcept
{
    m_cancel = true;
    {
        const lock_guard<mutex> guard(m_mtx);

        if (m_request)
        {
            // (the running WinHttp call returns with an error)
            ::WinHttpCloseHandle(static_cast<HINTERNET>(m_request));
            m_request = nullptr;
        }
    }
    if (m_thread.joinable() && m_thread.get_id() != this_thread::get_id())
    {
        try
        {
            m_thread.join();
        }
        catch (...)
        {
        }
    }
}

bool Updater::Stopped() const noexcept
{
    return m_cancel;
}

void Updater::SetRequest(void* request)
{
    const lock_guard<mutex> guard(m_mtx);
    m_request = request;
}

void Updater::Run(string version, Kind kind) noexcept
{
    Package package;
    package.kind = kind;
    package.version = version;
    Result result = Result::DownloadFailed;

    try
    {
        const string asset = AssetName(kind, version);
        const wstring folder = DownloadFolder();
        QDir().mkpath(QString::fromStdWString(folder));
        package.path = folder + L"\\" + ToWide(asset);

        spdlog::info("update: downloading {} {}", asset, version);

        // the checksums of the release first: nothing is installed without one
        string sums;
        bool mismatch = false;

        if (!Fetch(AssetUrl(version, "SHA256SUMS.txt"), MaxChecksumsSize, &sums, nullptr, nullptr, mismatch))
        {
            result = Stopped() ? Result::Cancelled : Result::DownloadFailed;
        }
        else if (const auto expected = FindChecksum(sums, asset); !expected)
        {
            spdlog::warn("update: no checksum for {}", asset);
            result = Result::ChecksumFailed;
        }
        else if (!Fetch(AssetUrl(version, asset), MaxPackageSize, nullptr, &package.path, &expected.value(), mismatch))
        {
            result = Stopped() ? Result::Cancelled : (mismatch ? Result::ChecksumFailed : Result::DownloadFailed);
        }
        else
        {
            // a signed Sonora Play only takes an update signed by the same publisher (the zip: its exe, when it's replaced)
            wchar_t exe[MAX_PATH * 2]{};
            ::GetModuleFileNameW(nullptr, exe, MAX_PATH * 2);

            if (kind == Kind::Installer && (!IsSonoraPlay(package.path, version) || !SignatureAcceptable(package.path, exe)))
            {
                spdlog::warn("update: the setup isn't the one of Sonora Play {} (version or signature)", version);
                ::DeleteFileW(package.path.c_str());
                result = Result::SignatureFailed;
            }
            else
            {
                package.sha256 = expected.value();
                result = Result::Ok;
            }
        }
    }
    catch (const exception& e)
    {
        spdlog::error("update: {}", e.what());
        result = Result::DownloadFailed;
    }
    catch (...)
    {
        result = Result::DownloadFailed;
    }
    spdlog::info("update: download of {} finished: {}", version, static_cast<int>(result));
    m_busy = false;

    if (!Stopped() && m_done)
    {
        m_done(result, package);
    }
}

bool Updater::Fetch(const wstring& startUrl, size_t maxSize, string* body, const wstring* file,
    const string* expectedSha256, bool& checksumMismatch)
{
    checksumMismatch = false;
    wstring url = startUrl;

    InternetHandle session;
#ifdef WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY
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
    ::WinHttpSetTimeouts(session.handle, 15000, 15000, 15000, 30000);

    for (int redirect = 0; redirect <= MaxRedirects; ++redirect)
    {
        wstring host;
        wstring path;

        if (Stopped() || !IsAllowedUrl(url, &host, &path))
        {
            spdlog::warn("update: refusing the URL {}", QString::fromStdWString(url).toStdString());
            return false;
        }
        InternetHandle connection;
        connection.handle = ::WinHttpConnect(session.handle, host.c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0);

        if (!connection.handle)
        {
            return false;
        }
        HINTERNET request = ::WinHttpOpenRequest(connection.handle, L"GET", path.c_str(), nullptr,
            WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);

        if (!request)
        {
            return false;
        }
        SetRequest(request);

        // closes the request unless Cancel() has done it already
        struct RequestGuard
        {
            Updater& updater;

            ~RequestGuard()
            {
                const lock_guard<mutex> guard(updater.m_mtx);

                if (updater.m_request)
                {
                    ::WinHttpCloseHandle(static_cast<HINTERNET>(updater.m_request));
                    updater.m_request = nullptr;
                }
            }
        } requestGuard{ *this };

        if (Stopped())
        {
            return false;
        }
        // every redirect is checked here
        DWORD disable = WINHTTP_DISABLE_REDIRECTS;
        ::WinHttpSetOption(request, WINHTTP_OPTION_DISABLE_FEATURE, &disable, sizeof(disable));

        if (!::WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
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
        if (status >= 300 && status < 400)
        {
            wchar_t location[4096]{};
            DWORD locationSize = sizeof(location) - sizeof(location[0]);

            if (!::WinHttpQueryHeaders(request, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX, location, &locationSize,
                WINHTTP_NO_HEADER_INDEX))
            {
                return false;
            }
            url = location;

            if (!url.empty() && url.front() == L'/')
            {
                url = L"https://" + host + url;
            }
            continue;
        }
        if (status != 200)
        {
            spdlog::info("update: HTTP status {}", status);
            return false;
        }
        uint64_t total = 0;
        {
            wchar_t length[32]{};
            DWORD lengthSize = sizeof(length) - sizeof(length[0]);

            if (::WinHttpQueryHeaders(request, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX, length, &lengthSize,
                WINHTTP_NO_HEADER_INDEX))
            {
                total = wcstoull(length, nullptr, 10);
            }
        }
        if (total > maxSize)
        {
            return false;
        }
        QFile out;
        QCryptographicHash hash(QCryptographicHash::Sha256);
        const QString partial = file ? QString::fromStdWString(*file + L".partial") : QString{};

        if (file)
        {
            out.setFileName(partial);

            if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate))
            {
                return false;
            }
        }
        uint64_t received = 0;
        vector<char> buffer(64 * 1024);

        for (;;)
        {
            DWORD read = 0;

            if (Stopped() || !::WinHttpReadData(request, buffer.data(), static_cast<DWORD>(buffer.size()), &read))
            {
                if (file)
                {
                    out.remove();
                }
                return false;
            }
            if (read == 0)
            {
                break;
            }
            received += read;

            if (received > maxSize)
            {
                if (file)
                {
                    out.remove();
                }
                return false;
            }
            if (file)
            {
                hash.addData(QByteArrayView(buffer.data(), static_cast<qsizetype>(read)));

                if (out.write(buffer.data(), read) != static_cast<qint64>(read))
                {
                    out.remove();
                    return false;
                }
            }
            else
            {
                body->append(buffer.data(), read);
            }
            if (file && m_progress)
            {
                m_progress(static_cast<int64_t>(received), static_cast<int64_t>(total));
            }
        }
        if (total != 0 && received != total)
        {
            if (file)
            {
                out.remove();
            }
            return false;
        }
        if (!file)
        {
            return true;
        }
        out.close();

        const string actual = hash.result().toHex().toStdString();

        if (!expectedSha256 || actual != *expectedSha256)
        {
            spdlog::warn("update: checksum mismatch ({} instead of {})", actual, expectedSha256 ? *expectedSha256 : string{});
            QFile::remove(partial);
            checksumMismatch = true;
            return false;
        }
        const QString target = QString::fromStdWString(*file);
        QFile::remove(target);
        return QFile::rename(partial, target);
    }
    return false;
}

Updater::Kind Updater::KindOf(const wstring& exePath)
{
    // Inno Setup puts its uninstaller (unins000.exe and unins000.dat) next to the installed exe
    const QDir folder = QFileInfo(QString::fromStdWString(exePath)).absoluteDir();
    const QStringList uninstallers = folder.entryList({ QStringLiteral("unins*.exe") }, QDir::Files);

    for (const QString& uninstaller : uninstallers)
    {
        QString data = uninstaller;
        data.chop(4);

        if (folder.exists(data + QStringLiteral(".dat")))
        {
            return Kind::Installer;
        }
    }
    return Kind::Portable;
}

bool Updater::IsValidVersion(const string& version)
{
    if (version.empty() || version.size() > 40)
    {
        return false;
    }
    // digits and dots, then an optional suffix
    size_t i = 0;
    int dots = 0;
    bool digit = false;

    for (; i < version.size() && version[i] != '-'; ++i)
    {
        const char c = version[i];

        if (c >= '0' && c <= '9')
        {
            digit = true;
        }
        else if (c == '.' && digit)
        {
            ++dots;
            digit = false;
        }
        else
        {
            return false;
        }
    }
    if (!digit || dots != 2)
    {
        return false;
    }
    if (i == version.size())
    {
        return true;
    }
    // "-beta.1"
    if (i + 1 == version.size())
    {
        return false;
    }
    for (++i; i < version.size(); ++i)
    {
        const char c = version[i];

        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '.' || c == '-'))
        {
            return false;
        }
    }
    return true;
}

string Updater::AssetName(Kind kind, const string& version)
{
    return "SonoraPlay-" + version + (kind == Kind::Installer ? "-setup.exe" : "-win64.zip");
}

wstring Updater::AssetUrl(const string& version, const string& asset)
{
    return L"https://github.com" + wstring(ReleaseDownloadPath) + ToWide(version) + L"/" + ToWide(asset);
}

bool Updater::IsAllowedUrl(const wstring& url, wstring* host, wstring* path)
{
    if (url.empty() || url.size() > 4000)
    {
        return false;
    }
    URL_COMPONENTS parts{};
    parts.dwStructSize = sizeof(parts);
    parts.dwHostNameLength = static_cast<DWORD>(-1);
    parts.dwUrlPathLength = static_cast<DWORD>(-1);
    parts.dwExtraInfoLength = static_cast<DWORD>(-1);
    parts.dwUserNameLength = static_cast<DWORD>(-1);

    if (!::WinHttpCrackUrl(url.c_str(), static_cast<DWORD>(url.size()), 0, &parts))
    {
        return false;
    }
    if (parts.nScheme != INTERNET_SCHEME_HTTPS || parts.nPort != INTERNET_DEFAULT_HTTPS_PORT || parts.dwUserNameLength != 0 ||
        !parts.lpszHostName || parts.dwHostNameLength == 0)
    {
        return false;
    }
    const wstring hostName(parts.lpszHostName, parts.dwHostNameLength);
    const bool github = ::CompareStringOrdinal(hostName.c_str(), -1, L"github.com", -1, TRUE) == CSTR_EQUAL;
    const bool assets = EndsWithNoCase(hostName, L".githubusercontent.com");

    if (!github && !assets)
    {
        return false;
    }
    if (host)
    {
        *host = hostName;
    }
    if (path)
    {
        *path = wstring(parts.lpszUrlPath ? wstring(parts.lpszUrlPath, parts.dwUrlPathLength) : L"/") +
            (parts.lpszExtraInfo ? wstring(parts.lpszExtraInfo, parts.dwExtraInfoLength) : wstring{});

        if (path->empty())
        {
            *path = L"/";
        }
    }
    return true;
}

optional<string> Updater::FindChecksum(const string& sums, const string& fileName)
{
    size_t start = 0;

    while (start < sums.size())
    {
        size_t end = sums.find('\n', start);

        if (end == string::npos)
        {
            end = sums.size();
        }
        string line = sums.substr(start, end - start);
        start = end + 1;

        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t'))
        {
            line.pop_back();
        }
        // "<64 hex>  <name>" (text) or "<64 hex> *<name>" (binary)
        if (line.size() < 66)
        {
            continue;
        }
        string hash = ToLower(line.substr(0, 64));

        if (!std::all_of(hash.begin(), hash.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }) ||
            line[64] != ' ')
        {
            continue;
        }
        string name = line.substr(65);

        if (!name.empty() && (name.front() == ' ' || name.front() == '*'))
        {
            name.erase(0, 1);
        }
        if (name == fileName)
        {
            return hash;
        }
    }
    return nullopt;
}

string Updater::Sha256OfFile(const wstring& path)
{
    QFile file(QString::fromStdWString(path));

    if (!file.open(QIODevice::ReadOnly))
    {
        return {};
    }
    QCryptographicHash hash(QCryptographicHash::Sha256);

    if (!hash.addData(&file))
    {
        return {};
    }
    return hash.result().toHex().toStdString();
}

Updater::Signature Updater::SignatureOf(const wstring& path, wstring* signer)
{
    WINTRUST_FILE_INFO fileInfo{};
    fileInfo.cbStruct = sizeof(fileInfo);
    fileInfo.pcwszFilePath = path.c_str();

    WINTRUST_DATA data{};
    data.cbStruct = sizeof(data);
    data.dwUIChoice = WTD_UI_NONE;
    data.fdwRevocationChecks = WTD_REVOKE_NONE;
    data.dwUnionChoice = WTD_CHOICE_FILE;
    data.pFile = &fileInfo;
    data.dwStateAction = WTD_STATEACTION_VERIFY;
    data.dwProvFlags = WTD_CACHE_ONLY_URL_RETRIEVAL;

    GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    const LONG status = ::WinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &action, &data);
    Signature result = Signature::Invalid;

    if (status == ERROR_SUCCESS)
    {
        result = Signature::Valid;

        if (signer)
        {
            signer->clear();

            if (CRYPT_PROVIDER_DATA* provider = ::WTHelperProvDataFromStateData(data.hWVTStateData))
            {
                if (CRYPT_PROVIDER_SGNR* sgnr = ::WTHelperGetProvSignerFromChain(provider, 0, FALSE, 0);
                    sgnr && sgnr->csCertChain > 0 && sgnr->pasCertChain && sgnr->pasCertChain[0].pCert)
                {
                    wchar_t name[512]{};

                    if (::CertGetNameStringW(sgnr->pasCertChain[0].pCert, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, nullptr, name, 512) > 1)
                    {
                        *signer = name;
                    }
                }
            }
            if (signer->empty())
            {
                result = Signature::Invalid;
            }
        }
    }
    else if (status == TRUST_E_NOSIGNATURE || status == TRUST_E_SUBJECT_FORM_UNKNOWN || status == TRUST_E_PROVIDER_UNKNOWN)
    {
        result = Signature::None;
    }
    data.dwStateAction = WTD_STATEACTION_CLOSE;
    ::WinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &action, &data);
    return result;
}

optional<wstring> Updater::SignerOf(const wstring& path)
{
    wstring signer;
    return SignatureOf(path, &signer) == Signature::Valid ? optional<wstring>(signer) : nullopt;
}

bool Updater::SignatureAcceptable(const wstring& file, const wstring& reference)
{
    wstring ours;

    switch (SignatureOf(reference, &ours))
    {
    case Signature::None:
        // an unsigned build (until the releases are signed): the checksum (and the version resource) is the check
        return true;

    case Signature::Valid:
    {
        wstring theirs;
        return SignatureOf(file, &theirs) == Signature::Valid && theirs == ours;
    }
    default:
        // this exe's own signature doesn't verify: something is wrong, nothing is installed
        return false;
    }
}

bool Updater::IsSonoraPlay(const wstring& file, const string& version)
{
    const auto trimmed = [](wstring text)
    {
        const auto first = text.find_first_not_of(L" \t");
        const auto last = text.find_last_not_of(L" \t");
        return first == wstring::npos ? wstring{} : text.substr(first, last - first + 1);
    };
    return trimmed(VersionString(file, L"ProductName")) == L"Sonora Play" &&
        trimmed(VersionString(file, L"ProductVersion")) == ToWide(BaseVersion(version));
}

wstring Updater::InstallerArguments(const wstring& readyFile, const wstring& relaunchArguments)
{
    // see docs/RELEASING.md
    wstring arguments = L"/SILENT /SUPPRESSMSGBOXES /NORESTART /SP- /relaunch=1 /readyfile=\"" + readyFile + L"\"";

    if (!relaunchArguments.empty())
    {
        arguments += L" /relaunchargs=\"" + relaunchArguments + L"\"";
    }
    return arguments;
}

wstring Updater::SetupReadyFile()
{
    return DownloadFolder() + L"\\setup-ready";
}

bool Updater::StartInstaller(const wstring& installer, const wstring& arguments, void*& process, unsigned long& error)
{
    process = nullptr;

    SHELLEXECUTEINFOW info{};
    info.cbSize = sizeof(info);
    info.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    info.lpVerb = L"open";
    info.lpFile = installer.c_str();
    info.lpParameters = arguments.c_str();
    info.nShow = SW_SHOWNORMAL;

    if (!::ShellExecuteExW(&info))
    {
        error = ::GetLastError();
        return false;
    }
    process = info.hProcess;
    error = ERROR_SUCCESS;
    return true;
}

bool Updater::HasEnded(void* process) noexcept
{
    return !process || ::WaitForSingleObject(static_cast<HANDLE>(process), 0) == WAIT_OBJECT_0;
}

void Updater::CloseProcess(void*& process) noexcept
{
    if (process)
    {
        ::CloseHandle(static_cast<HANDLE>(process));
        process = nullptr;
    }
}

bool Updater::ReplacePortableExe(const wstring& zip, const wstring& exePath, const string& version, wstring& error)
{
    const QString extractFolder = QString::fromStdWString(DownloadFolder()) + QStringLiteral("\\extract");
    QDir(extractFolder).removeRecursively();

    if (!QDir().mkpath(extractFolder))
    {
        error = L"can't create " + extractFolder.toStdWString();
        return false;
    }
    // tar.exe (bsdtar) is part of Windows 10 1803 and newer and reads zip files
    wchar_t system[MAX_PATH]{};
    ::GetSystemDirectoryW(system, MAX_PATH);
    const wstring tar = wstring(system) + L"\\tar.exe";
    const wstring folder = QDir::toNativeSeparators(extractFolder).toStdWString();
    DWORD exitCode = 1;

    if (!RunHidden(tar, L"\"" + tar + L"\" -xf \"" + zip + L"\" -C \"" + folder + L"\" " + ToWide(ExeName), 120000, exitCode) ||
        exitCode != 0)
    {
        error = L"can't extract the zip";
        return false;
    }
    const wstring newExe = folder + L"\\" + ToWide(ExeName);

    // a Sonora Play of the expected version, signed like this one (if this one is signed)
    if (!IsSonoraPlay(newExe, version))
    {
        error = L"the zip doesn't contain Sonora Play " + ToWide(version);
        return false;
    }
    if (!SignatureAcceptable(newExe, exePath))
    {
        error = L"the signature of the new exe doesn't match";
        return false;
    }
    // a running exe can be renamed, but not overwritten
    const wstring oldExe = exePath + L".old";
    ::DeleteFileW(oldExe.c_str());

    if (!::MoveFileExW(exePath.c_str(), oldExe.c_str(), MOVEFILE_REPLACE_EXISTING))
    {
        error = L"the folder of the exe isn't writable";
        return false;
    }
    if (!::MoveFileExW(newExe.c_str(), exePath.c_str(), MOVEFILE_COPY_ALLOWED | MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    {
        ::MoveFileExW(oldExe.c_str(), exePath.c_str(), MOVEFILE_REPLACE_EXISTING);
        error = L"can't put the new exe in place";
        return false;
    }
    QDir(extractFolder).removeRecursively();
    return true;
}

void Updater::CleanUp(const wstring& exePath) noexcept
{
    try
    {
        ::DeleteFileW((exePath + L".old").c_str());
        QDir(QString::fromStdWString(DownloadFolder())).removeRecursively();
    }
    catch (...)
    {
    }
}

wstring Updater::DownloadFolder()
{
    wchar_t temp[MAX_PATH + 1]{};
    const DWORD length = ::GetTempPathW(MAX_PATH + 1, temp);
    wstring folder = length > 0 && length <= MAX_PATH ? wstring(temp, length) : wstring(L".\\");

    if (!folder.empty() && folder.back() != L'\\')
    {
        folder += L'\\';
    }
    return folder + L"SonoraPlay-update";
}
