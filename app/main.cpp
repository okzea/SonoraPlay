#include <iostream>
#include <memory>
#include <string>
#include <stdexcept>
#include <mutex>
#include <thread>
#include <chrono>
#include <functional>
#include <algorithm>

#include "MainDlg.h"
#include "AppInfo.h"
#include "AppSettings.h"
#include "LayerCake.h"
#include "dnssd.h"
#include "libutils.h"
#include "definitions.h"
#include "localization/StringIDs.h"
#include "localization/LanguageManager.h"
#include "Trim.h"

#include "WindowsMultimediaStateReceiver.h"
#include "CrashHandler.h"
#include "Diagnostics.h"
#include "NetworkCheck.h"
#include "UiPreview.h"
#include "ui/AppIcon.h"
#include "ui/Controls.h"
#include "ui/Grouped.h"
#include "ui/Theme.h"

#include <spdlog/sinks/msvc_sink.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/spdlog.h>
#include <spdlog/async.h>

// this project uses Qt
// https://download.qt.io/official_releases/online_installers/
//
#include <QApplication>
#include <QMessageBox>
#include <QByteArray>
#include <QString>
#include <QFile>
#include <QFileInfo>
#include <QDateTime>

// DPAPI (CryptProtectData/CryptUnprotectData); windows.h is included "lean and mean" by LayerCake.h
#include <wincrypt.h>
#pragma comment(lib, "crypt32.lib")

using namespace std;
using namespace string_literals;
using namespace chrono_literals;

static SharedPtr<IValueCollection> LoadConfig();
static bool SaveConfig(const SharedPtr<IValueCollection>& config, bool force = false) noexcept;
static void InitializeConfig(const SharedPtr<IValueCollection>& config);

// -config=<name>: separate settings (and a separate AirPlay identity)
static string g_strConfigName;

// the settings of ShairportQt have been taken over in this session
static bool g_legacyConfigTakenOver = false;

//
// command line:
//   --background     no window, just the tray icon (used by the autostart entry)
//   -config=<name>   separate settings (letters and digits)
//   -log             write a log file
//   -debug           debug log level
//   --ui-preview=<dir>  renders the UI to PNG files and exits
//   --export-icon=<dir> writes the app icon (SonoraPlay.ico, SonoraPlay.png) and exits
//   --fix-network    (elevated, started by Sonora Play) lets AirPlay through: the network "private", firewall rules
//
// commandline parameters for debugging (Visual Studio):
// .../.vs/launch.vs.json
// https://stackoverflow.com/questions/30104520/adding-command-line-arguments-to-project
//
int main(int argc, char** argv)
{
    // --ui-preview=<dir>: renders the UI to PNG files and exits (no network, no audio)
    for (int nArg = 1; argv && nArg < argc; ++nArg)
    {
        // --fix-network: the elevated helper of "Fix" (no window, no mutex: Sonora Play itself is running)
        if (argv[nArg] && (strcmp(argv[nArg], "--fix-network") == 0 || strcmp(argv[nArg], "--fix-network=private") == 0))
        {
            wchar_t exe[MAX_PATH * 2]{};
            ::GetModuleFileNameW(nullptr, exe, MAX_PATH * 2);
            return NetworkCheck::RunFix(exe, strcmp(argv[nArg], "--fix-network=private") == 0);
        }
        if (argv[nArg] && strncmp(argv[nArg], "--ui-preview=", strlen("--ui-preview=")) == 0)
        {
            return RunUiPreview(argc, argv, QString::fromLocal8Bit(argv[nArg] + strlen("--ui-preview=")));
        }
        if (argv[nArg] && strncmp(argv[nArg], "--export-icon=", strlen("--export-icon=")) == 0)
        {
            return RunIconExport(argc, argv, QString::fromLocal8Bit(argv[nArg] + strlen("--export-icon=")));
        }
    }

    // a crash: a minidump and a note in %LOCALAPPDATA%\SonoraPlay\crashes, offered to be reported at the next start
    // (without the data folder there are no crash reports: "\crashes" alone would be the root of the drive)
    if (const wstring dataFolder = ::Diagnostics::DataFolder(); !dataFolder.empty())
    {
        CrashHandler::Install(dataFolder + L"\\crashes", AppInfo::Version);
    }

    // lets the installer (AppMutex) detect a running Sonora Play; the handles are closed by Windows at exit
    // (the single instance handling itself is done by MainDlg)
    (void)::CreateMutexW(nullptr, FALSE, AppInfo::AppMutexName);
    (void)::CreateMutexW(nullptr, FALSE, AppInfo::AppMutexNameGlobal);

    bool debugLogToFile = false;
    bool startInBackground = false;
    string strConfigName;
    bool debugLogLevel =
#ifndef NDEBUG
            true;
#else
            false;
#endif

    if (argv)
    {
        for (int nArg = 1; nArg < argc; ++nArg)
        {
            if (argv[nArg])
            {
                if (strstr(argv[nArg], "-background"))
                {
                    // "--background" (or "-background")
                    startInBackground = true;
                }
                else if (strstr(argv[nArg], "-log"))
                {
                    debugLogToFile = true;
                }
                else if (const char* configName = strstr(argv[nArg], "-config="))
                {
                    configName += strlen("-config=");

                    while (*configName)
                    {
                        const char c = *configName;

                        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))
                        {
                            strConfigName += c;
                        }
                        ++configName;
                    }
                    g_strConfigName = strConfigName;
                }
                else if (strstr(argv[nArg], "-debug"))
                {
                    debugLogLevel = true;
                }
            }
        }
    }
    // set random seed
    srand(static_cast<unsigned int>(time(nullptr)));

    setlocale(LC_ALL, "C");

    int result = -1;
    shared_ptr<spdlog::async_logger> logger;
    SharedPtr<IValueCollection> config;
    unique_ptr<QApplication> app;

    try
    {
        // we have to create the app-object here
        // because QT has to get to know the "main thread"
        app = make_unique<QApplication>(argc, argv);

        // (the display name is the title of message boxes, and is appended to the titles of the dialogs)
        QApplication::setApplicationName(QString::fromUtf8(AppInfo::Name));
        QApplication::setApplicationDisplayName(QString::fromUtf8(AppInfo::Name));
        // okzea fork: tray only, closing the settings window must not end the app (Quit in the tray does)
        QApplication::setQuitOnLastWindowClosed(false);
        QApplication::setApplicationVersion(QString::fromUtf8(AppInfo::Version));

        // the look: light/dark following Windows, our style, fonts and icons
        QApplication::setWindowIcon(ui::AppIcon::Icon());
        ui::Theme::Instance().Install(app.get());
        ui::InstallAccessibility();

        // init logger thread-pool
        spdlog::init_thread_pool(4096, 1);

        // create the logger
        logger = make_shared<spdlog::async_logger>(
            "SonoraPlay"s,
            spdlog::sinks_init_list
            {
                make_shared<spdlog::sinks::windebug_sink_mt>(),
                make_shared<spdlog::sinks::stdout_color_sink_mt>()
            },
            spdlog::thread_pool(), spdlog::async_overflow_policy::overrun_oldest);

        if (debugLogLevel)
        {
            logger->set_level(spdlog::level::level_enum::debug);
        }

        // make our logger the default-logger
        spdlog::set_default_logger(logger);

        // always: the recent log (info, a few hundred KB) for "Report a problem"
        ::Diagnostics::EnableRecentLog(strConfigName);

        spdlog::info("Starting {} {} ...", AppInfo::Name, AppInfo::Version);

        // loading the config
        config = LoadConfig();

        if (!debugLogToFile && VariantValue::Key("DebugLogFile").Has(config))
        {
            // enable "log to file" option, if config says so
            if (VariantValue::Key("DebugLogFile").Get<bool>(config))
            {
                debugLogToFile = true;
            }
        }

        // enable log to file, if enabled
        if (debugLogToFile)
        {
            EnableLogToFile(true, LOG_FILE_NAME);
        }
        // initializing the config
        InitializeConfig(config);

        // the look the user has chosen (like Windows, light or dark), the states of the switches ("On"/"Off")
        ui::Theme::Instance().SetSchemePreference(static_cast<ui::SchemePreference>(
            std::clamp(VariantValue::Key("Theme").TryGet<int>(config).value_or(0), 0, 2)));
        {
            const auto languageManager = GetLanguageManager(config);
            ui::ToggleSwitch::SetStateTexts(QString::fromUtf8(languageManager->GetString(StringID::SWITCH_ON).c_str()),
                QString::fromUtf8(languageManager->GetString(StringID::SWITCH_OFF).c_str()));
            ui::HelpButton::SetAccessibleTemplate(QString::fromUtf8(languageManager->GetString(StringID::HELP_MORE).c_str()));
        }

        // Persist right away (if anything has changed): on the very first run InitializeConfig() has
        // just generated the AirPlay identity (HWaddress), which must survive a logoff, a shutdown or a
        // killed process. Otherwise the receiver would show up as a new device after every boot.
        SaveConfig(config);

        // the audio output and the sound processing start with the user's settings
        AppSettings::ApplyOutputOptions(config);
        AppSettings::ApplySoundSettings(config);

        // the autostart entry of ShairportQt becomes ours (once), a stale entry of ours is repaired
        AppSettings::MaintainAutostart(strConfigName, g_legacyConfigTakenOver);

        // create MultimediaStateReceiver which integrates the MM-state into the System
        shared_ptr<IMultimediaStateReceiver> multimediaStateReceiver =
            make_shared<MultimediaStateReceiver>(VariantValue::Key("SystemIntegratedMultimediaControl").TryGet<bool>(config).value_or(true));

        // create GUI
        // (the dialog saves the settings whenever they change, on session end and on shutdown)
        MainDlg mainDialog(app.get(), config, strConfigName, startInBackground, std::move(multimediaStateReceiver),
            [&config]() -> bool
            {
                return SaveConfig(config);
            });

        // shows the window, or just the tray icon (--background, "start minimized to tray")
        // QT best practices:
        // https://de.slideshare.net/slideshow/how-to-make-your-qt-app-look-native/2622616
        mainDialog.Start();

        // enter the main loop (which blocks)
        result = app->exec();

        // make sure everything is down, even if the event loop has been left without closing the dialog
        mainDialog.Shutdown();

        // saving the config
        SaveConfig(config);

        // a portable copy has been updated: the new exe starts now that this one has let go of everything
        if (const wstring relaunch = mainDialog.RelaunchCommand(); !relaunch.empty())
        {
            wstring commandLine = relaunch;
            STARTUPINFOW startup{};
            startup.cb = sizeof(startup);
            PROCESS_INFORMATION process{};

            if (::CreateProcessW(nullptr, commandLine.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process))
            {
                ::CloseHandle(process.hThread);
                ::CloseHandle(process.hProcess);
                spdlog::info("started the updated exe");
            }
            else
            {
                spdlog::error("failed to start the updated exe: {}", ::GetLastError());
            }
        }

        spdlog::info("Terminating with result {}", result);
    }
    catch (const bad_alloc&)
    {
        spdlog::error("The system is out of memory");

        // no message box without having QT initialized, sorry
        if (app)
        {
            QMessageBox msgBox;
            msgBox.setText("The system is out of memory.");
            msgBox.addButton("Close", QMessageBox::AcceptRole);
            msgBox.setIcon(QMessageBox::Critical);
            msgBox.exec();
        }
    }
    catch (const runtime_error& e)
    {
        if (strcmp(e.what(), "main instance notified") != 0)
        {
            spdlog::error("Runtime error: {}", e.what());

            // no message box without having QT initialized, sorry
            if (app)
            {
                if (strstr(e.what(), "dnssd"))
                {
                    // Bonjour is probably lacking
                    ShowMessageBox(config, StringID::BONJOUR_INSTALL);
                }
                else
                {
                    QMessageBox msgBox;

                    msgBox.setText(e.what());
                    msgBox.setIcon(QMessageBox::Critical);
                    msgBox.exec();
                }
            }
        }
    }
    catch (...)
    {
        spdlog::dump_backtrace();
    }

    // teardown
    app.reset();
    config.Clear();
    logger.reset();
    spdlog::shutdown();

    return result;
}

//
// config persistence
//
// - the config is written atomically (temporary file + rename), so a crash, a killed process or a
//   power loss while saving never leaves a truncated/empty config behind
// - a config which can't be parsed is kept as backup (*.bak) before we start over with the defaults
// - secrets (AirPlay password, AirPlay 2 identity key) are encrypted with DPAPI on Windows
//
namespace
{
    enum class ReadResult
    {
        ok,
        notFound,
        failed
    };

    struct SecretKey
    {
        const char* name;           // in-memory key (plain value, as the rest of the app expects it)
        const char* protectedName;  // persisted key (DPAPI protected, base64)
        bool        isBlob;         // blob (BlobStream) or string value
        const char* flagName;       // boolean flag to reset, in case the secret can't be decrypted
    };

    constexpr SecretKey g_secretKeys[] =
    {
        { "Password",       "PasswordProtected",    false,  "HasPassword" },
        { "AirPlay2Key",    "AirPlay2KeyProtected", true,   nullptr },
    };

    mutex       g_mtxConfigFile;
    QByteArray  g_savedConfig;      // state of the last successful save (or of the loaded config)
    QByteArray  g_failedConfig;     // state of the last failed save (to not flood the log)
    bool        g_saveDisabled      = false;
    bool        g_registryCleaned   = false;

    // values which only exist at runtime
    bool IsRuntimeOnlyKey(const string& name) noexcept
    {
        return name == "RaopClients" || name == "LanguageManager";
    }
}

static wstring GetEnvironmentVariableString(const wchar_t* name)
{
    const DWORD size = ::GetEnvironmentVariableW(name, nullptr, 0);

    if (size == 0)
    {
        return {};
    }
    wstring value(size, L'\0');
    const DWORD length = ::GetEnvironmentVariableW(name, value.data(), size);

    if (length == 0 || length >= size)
    {
        return {};
    }
    value.resize(length);
    return value;
}

static bool IsDirectory(const wstring& path)
{
    const DWORD attributes = path.empty() ? INVALID_FILE_ATTRIBUTES : ::GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY);
}

static void AppendDelimiter(wstring& path)
{
    if (!path.empty() && path.back() != L'\\' && path.back() != L'/')
    {
        path += L'\\';
    }
}

// the config of ShairportQt: ~/.ShairportQt_Config[<name>].json
static QString GetLegacyConfigPath()
{
    const string fileName = ".ShairportQt_Config"s + g_strConfigName + ".json"s;

    // %HOMEDRIVE%%HOMEPATH% (Unicode aware)
    wstring home = GetEnvironmentVariableString(L"HOMEDRIVE") + GetEnvironmentVariableString(L"HOMEPATH");

    if (!IsDirectory(home))
    {
        const auto userProfile = GetEnvironmentVariableString(L"USERPROFILE");

        if (!userProfile.empty())
        {
            home = userProfile;
        }
    }
    AppendDelimiter(home);
    return QString::fromStdWString(home) + QString::fromStdString(fileName);
}

// the folder of the config (Windows: %APPDATA%\Sonora Play), empty if the legacy location is used
static QString GetConfigDirectory()
{
    static const QString directory = []() -> QString
    {
        wstring appData = GetEnvironmentVariableString(L"APPDATA");

        if (!IsDirectory(appData))
        {
            appData = GetEnvironmentVariableString(L"USERPROFILE");

            if (appData.empty())
            {
                return {};
            }
            AppendDelimiter(appData);
            appData += L"AppData\\Roaming";

            if (!IsDirectory(appData))
            {
                return {};
            }
        }
        AppendDelimiter(appData);
        return QString::fromStdWString(appData + AppInfo::NameW);
    }();
    return directory;
}

// Windows: %APPDATA%\Sonora Play\config[-<name>].json
static QString GetConfigPath()
{
    const QString directory = GetConfigDirectory();

    if (directory.isEmpty())
    {
        return GetLegacyConfigPath();
    }
    const string fileName = "config"s + (g_strConfigName.empty() ? ""s : "-"s + g_strConfigName) + ".json"s;
    return directory + QStringLiteral("\\") + QString::fromStdString(fileName);
}

static bool CreateConfigDirectory()
{
    const QString directory = GetConfigDirectory();

    if (directory.isEmpty())
    {
        return true;
    }
    const wstring path = directory.toStdWString();

    if (::CreateDirectoryW(path.c_str(), nullptr) || ::GetLastError() == ERROR_ALREADY_EXISTS)
    {
        return true;
    }
    spdlog::error("Failed (error: {}) to create the folder of the config: {}", ::GetLastError(), directory.toStdString());
    return false;
}

// First start of Sonora Play: take over the settings of ShairportQt (incl. "HWaddress" and "AirPlay2Key",
// so that the iPhones keep seeing the same receiver). The old file is kept.
static bool TakeOverLegacyConfig(const QString& configPath)
{
    const QString legacyPath = GetLegacyConfigPath();

    if (configPath == legacyPath || QFile::exists(configPath) || !QFile::exists(legacyPath))
    {
        return false;
    }
    if (!CreateConfigDirectory() || !QFile::copy(legacyPath, configPath))
    {
        spdlog::error("Failed to take over the settings of {} from {}", AppInfo::LegacyName, legacyPath.toStdString());
        return false;
    }
    // the legacy config is a hidden file
    const wstring path = configPath.toStdWString();
    const DWORD attributes = ::GetFileAttributesW(path.c_str());

    if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_READONLY)))
    {
        ::SetFileAttributesW(path.c_str(), attributes & ~(FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_READONLY));
    }
    spdlog::info("Took over the settings of {} from {}", AppInfo::LegacyName, legacyPath.toStdString());
    return true;
}

static bool ProtectData(const vector<uint8_t>& plain, string& protectedBase64)
{
    DATA_BLOB in{ static_cast<DWORD>(plain.size()), const_cast<BYTE*>(plain.data()) };
    DATA_BLOB out{};

    if (!::CryptProtectData(&in, L"AirPlay receiver secret", nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out))
    {
        spdlog::error("CryptProtectData failed: {}", ::GetLastError());
        return false;
    }
    const ScopeContext freeOut([&out]() {
        ::LocalFree(out.pbData);
    });
    const QByteArray encrypted(reinterpret_cast<const char*>(out.pbData), static_cast<int>(out.cbData));
    protectedBase64 = encrypted.toBase64().toStdString();
    return true;
}

static bool UnprotectData(const string& protectedBase64, vector<uint8_t>& plain)
{
    QByteArray encrypted = QByteArray::fromBase64(QByteArray::fromStdString(protectedBase64));

    if (encrypted.isEmpty())
    {
        return false;
    }
    DATA_BLOB in{ static_cast<DWORD>(encrypted.size()), reinterpret_cast<BYTE*>(encrypted.data()) };
    DATA_BLOB out{};

    if (!::CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out))
    {
        spdlog::error("CryptUnprotectData failed: {}", ::GetLastError());
        return false;
    }
    const ScopeContext freeOut([&out]() {
        ::SecureZeroMemory(out.pbData, out.cbData);
        ::LocalFree(out.pbData);
    });
    plain.assign(out.pbData, out.pbData + out.cbData);
    return true;
}

static vector<uint8_t> GetSecretBytes(const SharedPtr<IValueCollection>& config, const SecretKey& secret)
{
    const VariantValue::Key key(secret.name);

    if (secret.isBlob)
    {
        return key.Get<vector<uint8_t>>(config);
    }
    const auto value = key.Get<string>(config);
    return vector<uint8_t>(value.begin(), value.end());
}

static void SetSecretBytes(const SharedPtr<IValueCollection>& config, const SecretKey& secret, const vector<uint8_t>& plain)
{
    const VariantValue::Key key(secret.name);

    if (secret.isBlob)
    {
        key.Set(config, MakeShared<BlobStream>(plain.size(), plain.data()));
    }
    else
    {
        key.Set(config, string(plain.begin(), plain.end()));
    }
}

// replaces the protected secrets of the loaded config by their plain values
static void UnprotectSecrets(const SharedPtr<IValueCollection>& config, bool& needsRewrite)
{
    for (const auto& secret : g_secretKeys)
    {
        const VariantValue::Key key(secret.name);
        const VariantValue::Key protectedKey(secret.protectedName);
        const auto protectedValue = protectedKey.TryGet<string>(config);

        if (protectedValue.has_value())
        {
            protectedKey.Remove(config);
            bool decrypted = false;

            vector<uint8_t> plain;

            if (UnprotectData(protectedValue.value(), plain))
            {
                SetSecretBytes(config, secret, plain);
                ::SecureZeroMemory(plain.data(), plain.size());
                decrypted = true;
            }
            if (!decrypted)
            {
                // e.g. the config has been copied from another user account or machine
                spdlog::error("Failed to decrypt \"{}\" from the config - it has to be set again", secret.name);
                key.Remove(config);

                if (secret.flagName)
                {
                    VariantValue::Key(secret.flagName).Set(config, false);
                }
                needsRewrite = true;
            }
        }
        else if (key.Has(config) && !GetSecretBytes(config, secret).empty())
        {
            // stored in plain text by a previous version -> rewrite it protected
            spdlog::info("Protecting \"{}\" in the config", secret.name);
            needsRewrite = true;
        }
    }
}

// replaces the plain secrets of the snapshot by their protected values
static void ProtectSecrets(const SharedPtr<IValueCollection>& snapshot)
{
    for (const auto& secret : g_secretKeys)
    {
        const VariantValue::Key key(secret.name);

        if (!key.Has(snapshot))
        {
            continue;
        }
        vector<uint8_t> plain = GetSecretBytes(snapshot, secret);

        if (plain.empty())
        {
            // nothing to protect
            continue;
        }
        string protectedValue;

        if (ProtectData(plain, protectedValue))
        {
            VariantValue::Key(secret.protectedName).Set(snapshot, protectedValue);
            key.Remove(snapshot);
        }
        else
        {
            spdlog::error("Failed to protect \"{}\" - it is stored unprotected", secret.name);
        }
        ::SecureZeroMemory(plain.data(), plain.size());
    }
}

// copy of the persistent part of the config
static SharedPtr<IValueCollection> CreatePersistentSnapshot(const SharedPtr<IValueCollection>& config)
{
    SharedPtr<IValueCollection> snapshot = MakeShared<ValueCollection>();
    const size_t count = config->Count();

    for (size_t i = 0; i < count; ++i)
    {
        Variant key;
        const Variant value = config->ByIndex(i, &key);

        if (key.vt == VT_EMPTY)
        {
            // the collection has shrunk meanwhile
            break;
        }
        const string name = VariantValue::Get<string>(key);

        if (name.empty() || IsRuntimeOnlyKey(name))
        {
            continue;
        }

        if (value.vt == VT_UNKNOWN)
        {
            if (!value.punkVal)
            {
                continue;
            }
            // Deep copy of blobs: other threads read these streams concurrently (e.g. "HWaddress"),
            // so we must not move their read position while serializing.
            if (const auto* blob = dynamic_cast<const BlobStream*>(value.punkVal))
            {
                VariantValue::Key(name).Set(snapshot, MakeShared<BlobStream>(blob->GetBuffer()));
                continue;
            }
            SharedPtr<IStream> stream;
            SharedPtr<IValueCollection> collection;

            if (FAILED(value.punkVal->QueryInterface(IID_IStream, (void**)&stream.p)) &&
                FAILED(value.punkVal->QueryInterface(IID_IValueCollection, (void**)&collection.p)))
            {
                // some runtime object, which can't be persisted anyway
                continue;
            }
        }
        snapshot->Set(VariantValue::Key(name), value);
    }
    return snapshot;
}

static QByteArray SerializeConfig(const SharedPtr<IValueCollection>& config, JsonFormat format)
{
    auto configStream = MakeShared<BlobStream>();

    if (!ToJson(config, configStream, format))
    {
        throw runtime_error("failed to serialize the config");
    }
    const auto buffer = configStream->GetBuffer();
    return QByteArray(reinterpret_cast<const char*>(buffer.data()), static_cast<int>(buffer.size()));
}

static SharedPtr<IValueCollection> ParseConfig(const QByteArray& data)
{
    if (data.isEmpty())
    {
        return {};
    }
    auto configStream = MakeShared<BlobStream>(static_cast<size_t>(data.size()), data.constData());
    auto config = MakeShared<ValueCollection>();

    if (!FromJson(config, configStream))
    {
        return {};
    }
    return config;
}

static ReadResult ReadConfigFile(const QString& path, QByteArray& data)
{
    QFile file(path);

    if (!file.exists())
    {
        return ReadResult::notFound;
    }

    for (int attempt = 1; ; ++attempt)
    {
        if (file.open(QIODevice::ReadOnly))
        {
            data = file.readAll();
            const bool ok = file.error() == QFileDevice::NoError;
            file.close();

            if (ok)
            {
                return ReadResult::ok;
            }
        }

        if (attempt >= 5)
        {
            spdlog::error("Failed to read config file {}: {}", path.toStdString(), file.errorString().toStdString());
            return ReadResult::failed;
        }
        // e.g. a virus scanner might hold the file for a moment
        this_thread::sleep_for(100ms);
    }
}

// keeps a copy of a config, which we can't use
static bool BackupConfigFile(const QString& path)
{
    QString backupPath = path + QStringLiteral(".bak");

    if (QFile::exists(backupPath))
    {
        backupPath = path + QStringLiteral(".") +
            QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss")) + QStringLiteral(".bak");
    }

    if (QFile::copy(path, backupPath))
    {
        spdlog::warn("Kept a backup of the unusable config: {}", backupPath.toStdString());
        return true;
    }
    spdlog::error("Failed to backup the unusable config {} to {}", path.toStdString(), backupPath.toStdString());
    return false;
}

static bool WriteConfigFile(const QString& path, const QByteArray& data, bool report)
{
    const wstring target = path.toStdWString();
    const wstring temp = target + L"." + to_wstring(::GetCurrentProcessId()) + L".tmp";

    // A dot file in the home folder (legacy location) is "hidden": the temporary file is created
    // with the attributes the config should have, the renamed config inherits them.
    const bool hidden = QFileInfo(path).fileName().startsWith(QLatin1Char('.'));
    HANDLE file = ::CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
        hidden ? FILE_ATTRIBUTE_HIDDEN : FILE_ATTRIBUTE_NORMAL, nullptr);

    if (file == INVALID_HANDLE_VALUE)
    {
        if (report)
        {
            spdlog::error("Failed (error: {}) to create temporary config file {}", ::GetLastError(), path.toStdString());
        }
        return false;
    }
    DWORD written = 0;
    const DWORD size = static_cast<DWORD>(data.size());
    bool ok = ::WriteFile(file, data.constData(), size, &written, nullptr) && written == size;

    // make sure the data is on the disk before we replace the old config
    ok = ok && ::FlushFileBuffers(file);

    DWORD error = ok ? ERROR_SUCCESS : ::GetLastError();
    ::CloseHandle(file);

    if (ok)
    {
        constexpr DWORD moveFlags = MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH;

        ok = ::MoveFileExW(temp.c_str(), target.c_str(), moveFlags) != FALSE;
        error = ok ? ERROR_SUCCESS : ::GetLastError();

        if (!ok && error == ERROR_ACCESS_DENIED)
        {
            // a read-only config can't be replaced
            const DWORD attributes = ::GetFileAttributesW(target.c_str());

            if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_READONLY) &&
                ::SetFileAttributesW(target.c_str(), attributes & ~FILE_ATTRIBUTE_READONLY))
            {
                ok = ::MoveFileExW(temp.c_str(), target.c_str(), moveFlags) != FALSE;
                error = ok ? ERROR_SUCCESS : ::GetLastError();
            }
        }
    }

    if (!ok)
    {
        ::DeleteFileW(temp.c_str());

        if (report)
        {
            spdlog::error("Failed (error: {}) to write config file {}", error, path.toStdString());
        }
    }
    return ok;
}

static bool WriteConfig(const QByteArray& data, bool report)
{
    const QString configPath = GetConfigPath();

    // (e.g. the very first start: %APPDATA%\Sonora Play doesn't exist yet)
    CreateConfigDirectory();

    if (WriteConfigFile(configPath, data, report))
    {
        if (!g_registryCleaned)
        {
            // remove the fallback copy (if any)
            RemoveValueFromRegistry(HKEY_CURRENT_USER, "config");
            g_registryCleaned = true;
        }
        return true;
    }

    // fallback: store the config in the registry
    const vector<uint8_t> configData(data.constData(), data.constData() + data.size());
    const auto configDataHex = EncodeToHex(configData);

    if (!PutValueToRegistry(HKEY_CURRENT_USER, "config", configDataHex.c_str()))
    {
        if (report)
        {
            spdlog::error("Failed (error: {}) to write config to registry", GetLastError());
        }
        return false;
    }
    g_registryCleaned = false;

    // the loader prefers the file, so we must get rid of the outdated one
    ::DeleteFileW(configPath.toStdWString().c_str());

    if (report)
    {
        spdlog::info("Succeeded to write config to registry");
    }
    return true;
}

static SharedPtr<IValueCollection> LoadConfig()
{
    const QString configPath = GetConfigPath();

    // first start of Sonora Play after ShairportQt?
    g_legacyConfigTakenOver = TakeOverLegacyConfig(configPath);

    spdlog::debug("read config file: {}", configPath.toStdString());

    SharedPtr<IValueCollection> config;
    bool needsRewrite = false;
    QByteArray data;

    switch (ReadConfigFile(configPath, data))
    {
    case ReadResult::ok:
    {
        config = ParseConfig(data);

        if (!config.IsValid())
        {
            spdlog::error("Failed to parse config file {} - starting with the default settings", configPath.toStdString());

            // never overwrite a config, which we couldn't backup
            g_saveDisabled = !BackupConfigFile(configPath);
            needsRewrite = true;
        }
    }
    break;

    case ReadResult::failed:
    {
        spdlog::error("Failed to load config file {} - starting with the default settings", configPath.toStdString());

        // never overwrite a config, which we couldn't backup
        g_saveDisabled = !BackupConfigFile(configPath);
        needsRewrite = true;
    }
    break;

    case ReadResult::notFound:
    {
        string configDataHex;

        if (GetValueFromRegistry(HKEY_CURRENT_USER, "config", configDataHex))
        {
            spdlog::info("Config file not found. Load from registry instead");
            const auto configData = DecodeFromHex(configDataHex);

            config = ParseConfig(QByteArray(reinterpret_cast<const char*>(configData.data()), static_cast<int>(configData.size())));

            if (!config.IsValid())
            {
                spdlog::error("Failed to parse config from registry");
            }
            else
            {
                spdlog::info("Succeeded to load config from registry");
            }
        }
        // (re-)create the config file
        needsRewrite = true;
    }
    break;
    }

    if (g_saveDisabled)
    {
        spdlog::error("Settings will not be saved in this session, the existing config file is kept untouched");
    }

    if (!config.IsValid())
    {
        config = MakeShared<ValueCollection>();
        needsRewrite = true;
    }
    UnprotectSecrets(config, needsRewrite);

    if (!needsRewrite)
    {
        // baseline for the "anything changed?" check of SaveConfig()
        try
        {
            const lock_guard<mutex> guard(g_mtxConfigFile);
            g_savedConfig = SerializeConfig(CreatePersistentSnapshot(config), JsonFormat::compact);
        }
        catch (const exception& e)
        {
            spdlog::error("Failed to serialize the config: {}", e.what());
        }
    }
    return config;
}

// saves the config, if it has changed since the last save (or if forced)
static bool SaveConfig(const SharedPtr<IValueCollection>& config, bool force /*= false*/) noexcept
{
    try
    {
        if (!config.IsValid() || g_saveDisabled)
        {
            return false;
        }
        const lock_guard<mutex> guard(g_mtxConfigFile);

        auto snapshot = CreatePersistentSnapshot(config);
        const QByteArray state = SerializeConfig(snapshot, JsonFormat::compact);

        if (!force && !g_savedConfig.isEmpty() && state == g_savedConfig)
        {
            // nothing has changed
            return true;
        }
        ProtectSecrets(snapshot);

        const QByteArray data = SerializeConfig(snapshot, JsonFormat::humanreadable);

        if (WriteConfig(data, state != g_failedConfig))
        {
            g_savedConfig = state;
            g_failedConfig.clear();
            spdlog::debug("config saved");
            return true;
        }
        g_failedConfig = state;
    }
    catch (const exception& e)
    {
        spdlog::error("Failed to save config: {}", e.what());
    }
    catch (...)
    {
        spdlog::error("Failed to save config");
    }
    return false;
}

static string GetHostName()
{
    wchar_t hostname[MAX_COMPUTERNAME_LENGTH + 1] = { 0 };
    DWORD dwHostname = MAX_COMPUTERNAME_LENGTH + 1;

    if (::GetComputerNameW(hostname, &dwHostname) && hostname[0])
    {
        return CW2AEX(wstring{ hostname, wcsnlen(hostname, MAX_COMPUTERNAME_LENGTH + 1) });
    }
    return {};
}

static void InitializeConfig(const SharedPtr<IValueCollection>& config)
{
    // create Language Manager
    VariantValue::Key("LanguageManager").Set(config, MakeShared<Localization::LanguageManager>());

    if (VariantValue::Key("Language").Has(config))
    {
        // set language from config (language override)
        const auto language = VariantValue::Key("Language").Get<string>(config);

        GetLanguageManager(config)->SetCurrentLanguage(language);
        spdlog::debug("set language from config: {}", language);
    }
    else
    {
        // test
        // GetLanguageManager(config)->SetCurrentLanguage("en-en"s);
        // GetLanguageManager(config)->SetCurrentLanguage("ja-jp"s);

        // log the system language
        spdlog::debug("current language is: {}", GetLanguageManager(config)->GetCurrentLanguage());
    }

    // create HW Address if not available yet
    if (!VariantValue::Key("HWaddress").Has(config) ||
        VariantValue::Key("HWaddress").Get<vector<uint8_t>>(config).size() != 6)
    {
        auto hwaddr = MakeShared<BlobStream>();

        BYTE b = 0;
        hwaddr->Write(&b, 1, nullptr);

        while (hwaddr->GetSize() != 6)
        {
            b = LOBYTE(CreateRand(255));
            hwaddr->Write(&b, 1, nullptr);
        }
        VariantValue::Key("HWaddress").Set(config, hwaddr);
        spdlog::info("created a new AirPlay identity");
    }

    // create AP Name if not available yet (the name of an existing config is kept as it is)
    if (!VariantValue::Key("APname").Has(config) || VariantValue::Key("APname").Get<string>(config).empty())
    {
        // The name of the PC, unless it's one generated by Windows ("DESKTOP-7H2K9QL"):
        // the iPhone's list should rather show "Sonora Play" then.
        string apName = GetHostName();
        const string lowerName = CopyToLower(apName);

        if (lowerName.rfind("desktop-", 0) == 0 || lowerName.rfind("laptop-", 0) == 0 || lowerName.rfind("win-", 0) == 0)
        {
            apName.clear();
        }
        if (!apName.empty())
        {
            // Shairport4w (the predecessor of ShairportQt) may use the name of the PC already
            string legacyApName;
            GetValueFromRegistry(HKEY_CURRENT_USER, "ApName", legacyApName, "Software\\Shairport4w");

            if (CopyToLower(legacyApName) == lowerName)
            {
                apName.clear();
            }
        }
        VariantValue::Key("APname").Set(config, apName.empty() ? string(AppInfo::Name) : apName);
    }

    // buffering (latency preset) and audio output options
    AppSettings::InitializePlaybackConfig(config);

    // AirPlay 2 is on, unless the user has switched it off
    // (it isn't offered while a password is set: AirPlay 2 doesn't support it yet)
    if (!VariantValue::Key("EnableAirPlay2").TryGet<bool>(config).has_value())
    {
        VariantValue::Key("EnableAirPlay2").Set(config, true);
    }

    // create volume value if necessary
    // limits are 0db and -144db (factored 1000)
    if (!VariantValue::Key("Volume").Has(config) ||
        (VariantValue::Key("Volume").Get<double>(config) > (MAX_DB_VOLUME * 1000) ||
            VariantValue::Key("Volume").Get<double>(config) < (MIN_DB_VOLUME * 1000)
            )
        )
    {
        // 0 db
        VariantValue::Key("Volume").Set(config, 0);
    }
}
