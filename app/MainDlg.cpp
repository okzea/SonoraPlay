#include "MainDlg.h"
#include <string>

#include <QApplication>
#include <QSizePolicy>
#include <QPainter>
#include <QDialog>
#include <QDialogButtonBox>
#include <QSpacerItem>
#include <QDesktopServices>
#include <QSlider>
#include <QComboBox>
#include <QMessageBox>
#include <QPushButton>
#include <QStringList>
#include <QUrl>
#include <QBuffer>
#include <QFile>
#include <QCloseEvent>
#include <QContextMenuEvent>
#include <QDir>
#include <QFileInfo>
#include <QSysInfo>
#include <QElapsedTimer>
#include <QLayout>
#include <QScopeGuard>
#include <QShortcut>
#include <QKeySequence>
#include <QVBoxLayout>
#if QT_CONFIG(sessionmanager)
#include <QSessionManager>
#endif

#include "localization/StringIDs.h"
#include <spdlog/spdlog.h>
#include "RaopServer.h"
#include "libutils.h"
#include "TimeLabel.h"
#include "definitions.h"
#include "audio/PlaySound.h"
#include "AppInfo.h"
#include "AppSettings.h"
#include "BugReportDlg.h"
#include "CrashHandler.h"
#include "Diagnostics.h"
#include "ConnectionInfo.h"
#include "MiniPlayerPolicy.h"
#include "SettingsDlg.h"
#include "Volume.h"
#include "UpdateChecker.h"
#include "Updater.h"
#include "ui/AppIcon.h"
#include "ui/Controls.h"
#include "ui/Icons.h"
#include "ui/MiniPlayer.h"
#include "ui/NoticeBar.h"
#include "ui/Style.h"
#include "ui/Theme.h"
#include "ui/TurntableView.h"
#include "ui/UpdateBanner.h"
#include <time.h>
#include <algorithm>
#include <cstring>
#include <cmath>
#include <utility>

#include <wintoastlib.h>
#include <shellapi.h>

using namespace std;
using namespace literals;

using namespace WinToastLib;

// Lets a toast notification (activated on a WinRT thread) safely reach the dialog,
// even if the toast outlives the dialog.
class MainDlg::ToastActivationTarget
{
public:
    explicit ToastActivationTarget(MainDlg* dlg) noexcept
        : m_dlg{ dlg }
    {
    }

    void Activate() noexcept
    {
        try
        {
            const lock_guard<mutex> guard(m_mtx);

            if (m_dlg)
            {
                // queued to the GUI thread
                emit m_dlg->ActivateWindow();
            }
        }
        catch (...)
        {
        }
    }

    void Detach() noexcept
    {
        try
        {
            const lock_guard<mutex> guard(m_mtx);
            m_dlg = nullptr;
        }
        catch (...)
        {
        }
    }

private:
    mutex       m_mtx;
    MainDlg*    m_dlg;
};

namespace
{
    vector<unsigned char> EncodePng(const QImage& image)
    {
        vector<unsigned char> result;

        if (!image.isNull())
        {
            QByteArray array;
            QBuffer buffer(&array);

            if (buffer.open(QIODevice::WriteOnly) && image.save(&buffer, "PNG", 100))
            {
                result.assign(array.constData(), array.constData() + array.size());
            }
        }
        return result;
    }

    // Single instance: the shared memory holds the UDP port of the running instance, which takes the "show" command.
    // Its name is the one of ShairportQt (which only reads the port): Sonora Play and ShairportQt with the same
    // AirPlay identity never run at the same time. The marker tells which of them is running.
    struct InstanceInfo
    {
        uint16_t    port;
        char        marker[14];
    };
    constexpr char InstanceMarker[sizeof(InstanceInfo::marker)] = "SonoraPlay";

    QString ToQString(const char* utf8)
    {
        return QString::fromUtf8(utf8);
    }

}

MainDlg::MainDlg(QApplication* app,
    const SharedPtr<IValueCollection>& config,
    const std::string& configName,
    bool startInBackground,
    shared_ptr<IMultimediaStateReceiver>&& multimediaStateReceiver,
    std::function<bool()> saveConfig)
    : m_app{ app }
    , m_config{ config }
    , m_strConfigName{ configName }
    , m_startInBackground{ startInBackground }
    , m_dnsSD{ MakeShared<DnsSD>(VariantValue::Key("ForceNativeDnsSD").TryGet<bool>(config).value_or(false)) }
    , m_saveConfig{ std::move(saveConfig) }
    , m_iconApp{ ui::AppIcon::Icon() }
    , m_multimediaStateReceiver { std::move(multimediaStateReceiver) }
    , m_asyncTasks{ 5, true }
{
    assert(m_app);
    assert(m_multimediaStateReceiver);

    m_mediaControlEnabled = !VariantValue::Key("NoMediaControl").TryGet<bool>(m_config).value_or(false);

    if (VariantValue::Key("GlobalInstanceHandler").TryGet<bool>(config).value_or(true))
    {
        // connect to global instance object
        // (the name of ShairportQt: see InstanceInfo)
        const auto identity = EncodeToHex(VariantValue::Key("HWaddress").Get<vector<uint8_t>>(config), true);
        const auto instanceName = string(AppInfo::LegacyName) + "_"s + identity;
        m_instance = new QSharedMemory(instanceName.c_str(), this);
        m_instanceGuard = make_unique<InstanceGuard>(L"SonoraPlay_Instance_"s + wstring(identity.begin(), identity.end()));

        // Is there a running instance which holds the shared memory? It's told to show its window.
        enum class Running { No, Told, Silent };

        const auto tellRunning = [&]() -> Running
        {
            if (!m_instance->attach())
            {
                return Running::No;
            }
            spdlog::debug("successfully attached to instance memory: {}", instanceName);
            const uint16_t* port = static_cast<const uint16_t*>(m_instance->constData());

            if (!port)
            {
                spdlog::error("failed to get memory-data");
                m_instance->detach();
                return Running::Silent;
            }
            // (the memory of ShairportQt has room for the port only: the rest of its page is zero)
            const bool isSonoraPlay = m_instance->size() >= static_cast<qsizetype>(sizeof(InstanceInfo)) &&
                memcmp(static_cast<const InstanceInfo*>(m_instance->constData())->marker, InstanceMarker, sizeof(InstanceMarker)) == 0;
            const uint16_t runningPort = *port;
            m_instance->detach();

            if (!runningPort)
            {
                // (it has created the memory this moment, its port isn't written yet)
                return Running::Silent;
            }
            if (!isSonoraPlay)
            {
                // ShairportQt is running with the same AirPlay identity: two receivers with the same identity
                // confuse the senders, and the settings would be overwritten by each other
                spdlog::warn("{} is running with the same AirPlay identity", AppInfo::LegacyName);

                if (!m_startInBackground)
                {
                    ShowMessageBox(m_config, StringID::LEGACY_INSTANCE_RUNNING, nullptr, MsgBoxType::Warning);
                }
                return Running::Told;
            }
            if (m_startInBackground)
            {
                // e.g. the autostart, while Sonora Play is running already: nothing to do
                spdlog::info("already running: {} on Port: {}", instanceName, runningPort);
                return Running::Told;
            }
            // (this process has just been started by the user: it may hand the foreground over)
            ::AllowSetForegroundWindow(ASFW_ANY);
            RtpEndpoint notifier;

            if (notifier.SendTo("show", 4, runningPort))
            {
                // we've notified the main instance successfully -> terminate this instance
                spdlog::info("successfully signaled 'show' to instance memory: {} on Port: {}", instanceName, runningPort);
                return Running::Told;
            }
            spdlog::error("failed to send 'show'");
            return Running::Silent;
        };

        // Only the owner of the guard goes on. Another instance without the shared memory is just starting or it's
        // closing (which takes a few seconds): this one waits for it, it never runs next to it.
        QElapsedTimer waited;
        waited.start();

        for (unsigned long wait = 0;; wait = 250)
        {
            const bool owner = m_instanceGuard->Acquire(wait);
            const Running running = tellRunning();

            if (running == Running::Told)
            {
                throw runtime_error("main instance notified");
            }
            if (owner && running == Running::No)
            {
                break;
            }
            if (waited.elapsed() >= 15000)
            {
                spdlog::warn("another instance is running, but it doesn't respond: giving up");

                if (!m_startInBackground)
                {
                    ShowMessageBox(m_config, StringID::INSTANCE_NOT_RESPONDING, nullptr, MsgBoxType::Warning);
                }
                throw runtime_error("main instance notified");
            }
            if (owner)
            {
                // (an instance without the guard, which doesn't take the command: once more in a moment)
                this_thread::sleep_for(250ms);
            }
            else if (wait == 0)
            {
                spdlog::info("another instance is starting or closing: waiting for it");
            }
        }
        if (waited.elapsed() >= 250)
        {
            spdlog::info("the other instance has ended after {} ms", waited.elapsed());
        }
        if (m_instance->create(sizeof(InstanceInfo)))
        {
            InstanceInfo* info = static_cast<InstanceInfo*>(m_instance->data());
            assert(info);

            memcpy(info->marker, InstanceMarker, sizeof(InstanceMarker));
            m_instanceEndpoint = make_unique<RtpEndpoint>(this);
            info->port = m_instanceEndpoint->GetPort();
            spdlog::debug("successfully created instance memory: {} on Port: {}", instanceName,
                m_instanceEndpoint->GetPort());
        }
        else
        {
            spdlog::error("failed to create to instance memory: {}", instanceName);
        }
    }
    spdlog::info("DnsSD uses Bonjour: {}", m_dnsSD->UsesAppleBonjour() ? "yes" : "no");

    // a device which refuses the exclusive mode (told on an audio thread): remembered in the settings
    Audio::SetExclusiveRefusedHandler([this](const string& deviceId, const string& deviceName)
        {
            QMetaObject::invokeMethod(this, [this, id = QString::fromStdString(deviceId), name = QString::fromStdString(deviceName)]()
                {
                    OnExclusiveRefused(id, name);
                }, Qt::QueuedConnection);
        });

    // the album art without a sender (Windows media overlay): the app icon
    m_logoPng = EncodePng(ui::AppIcon::Render(256));

    m_currentVolume = VariantValue::Key("Volume").Get<int64_t>(m_config);

    // create signal/slot connections
    connect(this, &MainDlg::ShowMessage, this, &MainDlg::OnShowMessage);
    connect(this, &MainDlg::UpdateMMState, this, &MainDlg::OnUpdateMMState);
    connect(this, &MainDlg::UpdateWidgets, this, &MainDlg::OnUpdateWidgets);
    connect(this, &MainDlg::SetProgressInfo, this, &MainDlg::OnProgressInfo);
    connect(this, &MainDlg::SetConnectionInfo, this, &MainDlg::OnConnectionInfo);
    connect(this, &MainDlg::ShowStatus, this, &MainDlg::OnShowStatus);
    connect(this, &MainDlg::SetPlayState, this, &MainDlg::OnPlayState);
    connect(this, &MainDlg::ShowDmapInfo, this, &MainDlg::OnDmapInfo);
    connect(this, &MainDlg::ShowAlbumArt, this, &MainDlg::OnAlbumArt);
    connect(this, &MainDlg::ShowAdArt, this, &MainDlg::OnShowAdArt);
    connect(this, &MainDlg::ShowToastMessage, this, &MainDlg::OnShowToastMessage);
    connect(this, &MainDlg::ActivateWindow, this, &MainDlg::OnActivateWindow);
    connect(this, &MainDlg::HideWindow, this, &MainDlg::OnHideWindow);
    connect(this, &MainDlg::Quit, this, &MainDlg::OnQuit);
    connect(this, &MainDlg::UpdateCheckFinished, this, &MainDlg::OnUpdateCheckFinished);
    connect(this, &MainDlg::OpenUrl, this, &MainDlg::OnOpenUrl);
    connect(this, &MainDlg::UpdateDownloaded, this, &MainDlg::OnUpdateDownloaded, Qt::QueuedConnection);
    connect(this, &MainDlg::UpdateProgress, this, [this](qint64 received, qint64 total)
        {
            if (m_updateBanner && m_updateBanner->GetMode() == ui::UpdateBanner::Mode::Downloading)
            {
                m_updateBanner->SetProgress(total > 0 ? std::optional<qreal>(static_cast<qreal>(received) / total) : std::nullopt);
            }
        }, Qt::QueuedConnection);

    // shut down properly, also if the event loop is left without closing the dialog (e.g. at session end)
    connect(m_app, &QCoreApplication::aboutToQuit, this, [this]() { Shutdown(); });

#if QT_CONFIG(sessionmanager)
    // Windows session end (logoff, shutdown, restart): we might be killed without any further notice
    connect(m_app, &QGuiApplication::commitDataRequest, this, [this](QSessionManager&)
        {
            // (closing the window quits now, instead of hiding it in the tray)
            m_sessionEnding = true;
            PersistSettings();
        });
#endif

    m_toastActivationTarget = make_shared<ToastActivationTarget>(this);

    setWindowIcon(m_iconApp);
    setWindowTitle(m_strConfigName.empty() ? ToQString(AppInfo::Name) :
        ToQString(AppInfo::Name) + QStringLiteral(" (") + QString::fromStdString(m_strConfigName) + QStringLiteral(")"));

    // the window is a turntable; the settings, the sound and the mini player are behind its buttons
    CreateTurntableView();
    CreateMoreMenu();
    CreateMiniPlayer();

    QVBoxLayout* mainLayout = new QVBoxLayout(this);
    mainLayout->setContentsMargins(0, 0, 0, 0);
    mainLayout->setSpacing(0);

    // the notice (a crash last time, a network problem): above the turntable, only when there is one
    m_noticeFrame = new QWidget(this);
    {
        auto* frameLayout = new QVBoxLayout(m_noticeFrame);
        frameLayout->setContentsMargins(16, 12, 16, 0);
        m_notice = new ui::NoticeBar(m_noticeFrame);
        m_notice->SetCloseText(GetString(StringID::NOTICE_CLOSE));
        frameLayout->addWidget(m_notice);
        m_noticeFrame->setVisible(false);
        connect(m_notice, &ui::NoticeBar::ActionClicked, this, [this]()
            {
                if (!m_lastCrash.isEmpty())
                {
                    ReportProblem(std::exchange(m_lastCrash, QString{}));
                }
                else if (NetworkCheck::Result::CanFix(m_networkResult.MainProblem()))
                {
                    FixNetwork();
                }
                UpdateNotice();
            });
        connect(m_notice, &ui::NoticeBar::Closed, this, [this]()
            {
                if (!m_lastCrash.isEmpty())
                {
                    m_lastCrash.clear();
                }
                else if (!m_infoNotice.isEmpty())
                {
                    m_infoNotice.clear();
                }
                else
                {
                    // (until another problem comes up)
                    m_dismissedProblem = m_networkResult.MainProblem();
                }
                UpdateNotice();
            });
    }
    mainLayout->addWidget(m_noticeFrame);
    mainLayout->addWidget(m_view, 1);

    // a paused sender is shown for half an hour at most
    m_heldTimer = new QTimer(this);
    m_heldTimer->setSingleShot(true);
    m_heldTimer->setInterval(30 * 60 * 1000);
    connect(m_heldTimer, &QTimer::timeout, this, [this]()
        {
            if (!m_heldClient.isEmpty() && m_connectedClient.isEmpty())
            {
                spdlog::info("the paused sender hasn't come back for half an hour: its track is cleared");
                ClearSession();
            }
        });

    m_infoNoticeTimer = new QTimer(this);
    m_infoNoticeTimer->setSingleShot(true);
    m_infoNoticeTimer->setInterval(10000);
    connect(m_infoNoticeTimer, &QTimer::timeout, this, [this]()
        {
            m_infoNotice.clear();
            UpdateNotice();
        });

    // the network: checked every minute (not while a sender is connected: then it works)
    m_networkTimer = new QTimer(this);
    m_networkTimer->setInterval(60000);
    connect(m_networkTimer, &QTimer::timeout, this, &MainDlg::StartNetworkCheck);

    m_fixTimer = new QTimer(this);
    m_fixTimer->setInterval(500);
    connect(m_fixTimer, &QTimer::timeout, this, &MainDlg::CheckNetworkFix);

    setMinimumSize(m_view->minimumSizeHint());
    resize(m_view->sizeHint());

    // the frame follows the theme
    ui::Theme::Instance().RegisterWindow(this);

    auto geometry = VariantValue::Key("WindowGeometry").TryGet<vector<BYTE>>(m_config);

    // restore Window Geometry
    if (geometry.has_value())
    {
        const auto geometryBlob = std::move(geometry.value());

        const QByteArray geo((const char*)geometryBlob.data(), static_cast<int>(geometryBlob.size()));
        restoreGeometry(geo);
        m_savedGeometry = geo;
    }

    if (VariantValue::Key("KeepSticky").TryGet<bool>(m_config).value_or(false))
    {
        setWindowFlag(Qt::WindowStaysOnTopHint, true);
    }
    ConfigureSystemTray();

    // save the settings periodically, if they have changed (volume, window geometry, ...):
    // there is no guarantee that we get the chance to save them on exit (killed process, crash, power loss)
    m_persistTimer = new QTimer(this);
    m_persistTimer->setInterval(2000);
    connect(m_persistTimer, &QTimer::timeout, this, [this]() { PersistSettings(); });
    m_persistTimer->start();

    try
    {
        // okzea fork: no update checks and no self-update (m_updater and m_updateChecker stay null)

        // create a scheduler thread
        m_scheduler = make_unique<std::thread>([this]() { RunScheduler(); });

        // create the main RAOP service asynchronously, finally
        // (on the same worker as all later restarts, so they never overlap)
        m_raopRestartPending = true;
        m_raopWorker.emplace_back([this]() -> void
            {
                try
                {
                    ConfigureDacpBrowser();
                }
                catch (const exception& e)
                {
                    spdlog::error("failed to configure the DACP browser: {}", e.what());
                }
                RunRaopServiceRestart();
            });

        // the keyboard hook calls back into this object, so we install it last
        m_handleKeyboardHook = KeyboardHook::Setup(this);
    }
    catch (...)
    {
        // the destructor won't be called
        Shutdown();
        throw;
    }
}

MainDlg::~MainDlg()
{
    Shutdown();
}

// GUI thread only
void MainDlg::Shutdown() noexcept
{
    if (m_shutdownDone)
    {
        return;
    }
    // the settings window has its last word first (a text field which is still being edited, the equalizer)
    try
    {
        if (m_settingsDlg)
        {
            m_settingsDlg->close();
        }
        delete m_settingsDlg.data();
    }
    catch (...)
    {
    }
    m_shutdownDone = true;

    spdlog::info("Main Dialog: shutting down");

    Audio::SetExclusiveRefusedHandler(nullptr);

    // No more commands of a second start: without the shared memory it waits until this instance has ended
    // (the guard is still owned) and then runs itself, instead of telling a closing instance to show its window.
    try
    {
        m_instanceEndpoint.reset();

        if (m_instance && m_instance->isAttached())
        {
            if (!m_instance->detach())
            {
                throw runtime_error("detach returned 'false'");
            }
            spdlog::debug("successfully detached from instance memory");
        }
    }
    catch (const exception& e)
    {
        spdlog::error("failed to detach from instance memory: {}", e.what());
    }

    // no more release checks (cancels a running request)
    if (m_updateChecker)
    {
        m_updateChecker->Stop();
    }
    if (m_updater)
    {
        m_updater->Cancel();
    }
    if (m_updateIdleTimer)
    {
        m_updateIdleTimer->stop();
    }
    Updater::CloseProcess(m_setupProcess);
    delete m_updateBanner.data();

    // the network check (it takes a moment at most), the fix (keeps running elevated, it's just not watched any more)
    if (m_networkTimer)
    {
        m_networkTimer->stop();
    }
    if (m_fixTimer)
    {
        m_fixTimer->stop();
    }
    try
    {
        if (m_networkCheck.valid())
        {
            m_networkCheck.wait();
        }
    }
    catch (...)
    {
    }
    Updater::CloseProcess(m_fixProcess);

    // (a top-level window without a parent)
    delete m_miniPlayer.data();

    // save the settings first: at session end we might be terminated at any time
    try
    {
        StoreWindowGeometry(true);
    }
    catch (...)
    {
        spdlog::error("failed to save geometry");
    }
    PersistSettings();

    if (m_persistTimer)
    {
        m_persistTimer->stop();
    }

    // no more keyboard hook callbacks into this object
    m_handleKeyboardHook.reset();

    if (m_toastActivationTarget)
    {
        m_toastActivationTarget->Detach();
    }

    if (m_systemTray)
    {
        m_systemTray->hide();
    }

    try
    {
        bool remoteControl = false;
        {
            const lock_guard<mutex> guard(m_mtx);
            remoteControl = m_currentDacpID.id != 0;
        }

        // is Dacp available?
        if (remoteControl)
        {
            // by chance ... try to convince the AirPlay sender
            // to stop playing via Dacp
            SendDacpCommandSync("stop"s);
        }
    }
    catch (...)
    {
    }

    try
    {
        {
            unique_lock<mutex> sync(m_mtx);

            // notify the scheduler thread and the workers that we're about to close
            m_dialogClosed = true;
            m_remoteControlAvailable = false;
            m_condDatachange.NotifyAndUnlock(sync);
        }

        // drop pending remote commands, wait for a running RAOP (re-)start
        // (which doesn't publish a new service anymore, now that m_dialogClosed is set)
        m_dacpCommandQueue.clear(true);
        m_raopWorker.clear(true);
        m_threadSetVolume.clear(true);

        map<uint64_t, DacpServicePtr> mapDacpService;
        DnsHandlePtr dacpBrowser;
        shared_ptr<RaopServer> raopServer;
        unique_ptr<std::thread> scheduler;

        {
            const lock_guard<mutex> guard(m_mtx);

            // swap all objects which we want to shutdown
            raopServer.swap(m_raopServer);
            mapDacpService.swap(m_mapDacpService);
            dacpBrowser.swap(m_dacpBrowser);
            scheduler.swap(m_scheduler);
        }

        if (scheduler)
        {
            if (scheduler->joinable())
            {
                try
                {
                    scheduler->join();
                }
                catch (...)
                {
                    assert(false);
                }
            }
            scheduler.reset();
        }

        // terminate the RAOP service synchronously (unpublishes the AirPlay service)
        raopServer.reset();

        {
            const lock_guard<mutex> guard(m_mtx);
            m_imageQueue.clear();
            m_timePointShowAlbumArt = 0;
        }

        // shutdown DACP browser
        dacpBrowser.reset();

        // remove all collected DACP infos
        mapDacpService.clear();
    }
    catch (const exception& e)
    {
        spdlog::error("failed to shut down the services: {}", e.what());
    }
    catch (...)
    {
        spdlog::error("failed to shut down the services");
    }

    // cleanup MultimediaStateReceiver
    m_multimediaStateReceiver->Cleanup();

    try
    {
        // wait for the remaining asynchronous operations
        list<future<void>> asyncOperations;
        {
            const lock_guard<mutex> guard(m_mtx);
            asyncOperations.swap(m_listAsyncOperations);
        }
        asyncOperations.clear();
    }
    catch (...)
    {
    }

    // anything changed meanwhile (e.g. the volume)?
    PersistSettings();
}

// GUI thread only
void MainDlg::PersistSettings() noexcept
{
    try
    {
        StoreWindowGeometry(false);

        if (m_saveConfig)
        {
            m_saveConfig();
        }
    }
    catch (const exception& e)
    {
        spdlog::error("failed to save the settings: {}", e.what());
    }
    catch (...)
    {
        spdlog::error("failed to save the settings");
    }
}

// GUI thread only
void MainDlg::StoreWindowGeometry(bool force)
{
    // the geometry of a hidden or minimized window isn't meaningful (unless we're closing)
    if (!force && (!isVisible() || isMinimized()))
    {
        return;
    }
    const QByteArray geometry = saveGeometry();

    if (geometry.isEmpty() || geometry == m_savedGeometry)
    {
        return;
    }
    m_savedGeometry = geometry;

    const auto blob = MakeShared<BlobStream>(static_cast<size_t>(geometry.size()), geometry.constData());
    VariantValue::Key("WindowGeometry").Set(m_config, blob);
}

// scheduler thread runs here
void MainDlg::RunScheduler() noexcept
{
    list<future<void>> listAsyncOperations;

    try
    {
        const QString   emptyString;
        uint64_t        garbageCounter  = 0;
        uint64_t        progressState   = 0;
        int             previousPos     = 0;
        bool            hasPlayingState = false;

        unique_lock<mutex> sync(m_mtx);

        for (;;)
        {
            // wait for event(s) with timeout of 1s
            if (m_condDatachange.WaitAndLock(sync, [this]() -> bool
                {
                    return m_dialogClosed;
                }, 1000) == cv_status::timeout)
            {
                auto raopServer = m_raopServer;
                sync.unlock();

                if (raopServer)
                {
                    int     duration{};
                    int     position{};
                    string  clientID;

                    if (raopServer->GetProgress(duration, position, clientID))
                    {
                        try
                        {
                            try
                            {
                                // AirPlay 2 senders aren't in the RAOP client collection
                                const auto client = raopServer->GetClient(clientID);

                                if (client.IsValid())
                                {
                                    auto clientInfo = VariantValue::Key("clientInfo").TryGet<string>(client);

                                    if (clientInfo.has_value())
                                    {
                                        clientID = std::move(clientInfo.value());
                                    }
                                }
                            }
                            catch (...)
                            {
                            }

                            emit SetProgressInfo(position, duration, QString::fromStdString(clientID));
                            emit SetConnectionInfo(QString::fromStdString(raopServer->GetConnectionInfo()));
                            progressState = 0;

                            if (raopServer->IsPlaying())
                            {
                                if (!hasPlayingState)
                                {
                                    hasPlayingState = true;
                                    emit SetPlayState(true);
                                }
                            }
                            else
                            {
                                if (hasPlayingState && previousPos == position)
                                {
                                    hasPlayingState = false;
                                    emit SetPlayState(false);
                                }
                            }
                            previousPos = position;
                        }
                        catch (...)
                        {
                        }
                    }
                    else if (progressState++ == 1)
                    {
                        // When we get here ... there is non RAOP client connected.
                        // (OnProgressInfo decides about the track: it stays while the sender can be resumed from here)
                        try
                        {
                            if (hasPlayingState)
                            {
                                hasPlayingState = false;
                                emit SetPlayState(false);
                            }
                            emit SetProgressInfo(0, 0, emptyString);
                            emit SetConnectionInfo(emptyString);
                        }
                        catch (...)
                        {
                        }
                    }
                    raopServer.reset();
                }

                if (++garbageCounter % 10 == 0)
                {
                    // garbage out the asynchronous operations
                    assert(!sync.owns_lock());
                    sync.lock();

                    for (auto asyncOperation = m_listAsyncOperations.begin(); asyncOperation != m_listAsyncOperations.end(); )
                    {
                        if (asyncOperation->wait_for(0ms) == future_status::ready)
                        {
                            asyncOperation = m_listAsyncOperations.erase(asyncOperation);
                        }
                        else
                        {
                            ++asyncOperation;
                        }
                    }
                    sync.unlock();
                }

                const auto timePointShowAlbumArt = m_timePointShowAlbumArt.load();

                // check, if any "show album art" action is pending...
                if (timePointShowAlbumArt && ((uint64_t) ::time(NULL)) >= timePointShowAlbumArt)
                {
                    assert(!sync.owns_lock());
                    sync.lock();

                    // reset the timer
                    m_timePointShowAlbumArt = 0ull;

                    // if an image is still pending...
                    if (!m_imageQueue.empty())
                    {
                        sync.unlock();

                        // ... schedule a call to Qt slot "OnAlbumArt" 
                        try
                        {
                            emit ShowAlbumArt();
                        }
                        catch (...)
                        {
                        }
                    }
                    else
                    {
                        sync.unlock();
                    }
                }
                assert(!sync.owns_lock());

                // volume changes?
                // check only, if no volume adjustments are ongoing
                if (m_threadSetVolume.threads() == 0)
                {
                    const int64_t currentVolume = VariantValue::Key("Volume").Get<int64_t>(m_config);

                    if (m_currentVolume != currentVolume)
                    {
                        m_currentVolume = currentVolume;
                        m_multimediaStateReceiver->OnUpdateVolume(pow(10.0, currentVolume * 0.00005));
                    }
                }

                // any toast message pending?
                int64_t toastDue = m_timePointShowToastMessage.load();

                if (toastDue != 0 && chrono::steady_clock::now().time_since_epoch().count() >= toastDue)
                {
                    // reset the timer (unless it has been re-armed meanwhile)
                    if (m_timePointShowToastMessage.compare_exchange_strong(toastDue, 0))
                    {
                        emit ShowToastMessage();
                    }
                }

                assert(!sync.owns_lock());
                sync.lock();
            }
            assert(sync.owns_lock());

            if (m_dialogClosed)
            {
                // join with the currently running asynchronous operations and exit
                listAsyncOperations = std::move(m_listAsyncOperations);
                break;
            }
        }
    }
    catch (const exception& e)
    {
        spdlog::error("unexpected exception in RunScheduler: {}", e.what());
    }
    catch (...)
    {
        spdlog::error("unexpected exception in RunScheduler");
    }
}

void MainDlg::CreateTurntableView()
{
    m_view = new ui::TurntableView(this);

    m_labelTotalTimeTitleInfo = new TimeLabel(m_config, TimeLabel::undefinedTimeLabel);
    m_view->SetRemainingLabel(m_labelTotalTimeTitleInfo);
    m_view->SetAccessibleTexts(GetString(StringID::ACCESSIBLE_PROGRESS), GetString(StringID::ACCESSIBLE_VOLUME_LEVEL),
        GetString(StringID::ACCESSIBLE_RECORD));
    m_view->SetButtonTexts(GetString(StringID::BUTTON_SOUND_EQ), GetString(StringID::BUTTON_SETTINGS), GetString(StringID::BUTTON_MINI_PLAYER));
    m_view->SetSpinEnabled(VariantValue::Key("SpinRecord").TryGet<bool>(m_config).value_or(true));

    //
    // https://openairplay.github.io/airplay-spec/audio/remote_control.html
    //
    connect(m_view->PreviousButton(), &QAbstractButton::clicked, this, [this]() { SendDacpCommand("previtem"s); });
    connect(m_view->NextButton(), &QAbstractButton::clicked, this, [this]() { SendDacpCommand("nextitem"s); });
    connect(m_view->PlayPauseButton(), &QAbstractButton::clicked, this, &MainDlg::OnPlayPauseClicked);
    connect(m_view->SoundButton(), &QAbstractButton::clicked, this, &MainDlg::OnSound);
    connect(m_view->SettingsButton(), &QAbstractButton::clicked, this, &MainDlg::OnOptions);
    connect(m_view->MiniPlayerButton(), &QAbstractButton::clicked, this, &MainDlg::OnMiniPlayer);

    // the volume slider: the sender steps to the level ("Volume": -30000..0)
    connect(m_view, &ui::TurntableView::VolumeRequested, this, [this](qreal level)
        {
            SetVolume(Volume::LinearFromVolume(Volume::VolumeFromLevel(level)));
        });

    m_view->SetStatus(ui::TurntableView::Status::Starting, GetString(StringID::STATUS_STARTING));
    m_view->SetRemoteControlAvailable(false);
    UpdateMultimediaControlAccessibleNames();

    // the level of the sender's volume (while the window is shown)
    m_volumeTimer = new QTimer(this);
    m_volumeTimer->setInterval(300);
    connect(m_volumeTimer, &QTimer::timeout, this, [this]() { UpdateVolumeLevel(); });
}

// the mini player: created right away (hidden), shown by UpdateMiniPlayer
void MainDlg::CreateMiniPlayer()
{
    m_miniPlayer = new ui::MiniPlayer;
    m_miniPlayer->setWindowTitle(windowTitle());
    m_miniPlayer->SetTexts(GetString(StringID::MINI_OPEN), GetString(StringID::MINI_HIDE));
    m_miniPlayer->SetCorner(static_cast<ui::ScreenCorner>(std::clamp(VariantValue::Key("MiniPlayerCorner").TryGet<int>(m_config).value_or(3), 0, 3)), this);
    m_miniPlayer->SetRemoteControlAvailable(false);

    m_miniPlayer->PreviousButton()->setAccessibleName(GetString(StringID::ACCESSIBLE_PREV_TRACK));
    m_miniPlayer->NextButton()->setAccessibleName(GetString(StringID::ACCESSIBLE_NEXT_TRACK));

    connect(m_miniPlayer->PreviousButton(), &QAbstractButton::clicked, this, [this]() { SendDacpCommand("previtem"s); });
    connect(m_miniPlayer->NextButton(), &QAbstractButton::clicked, this, [this]() { SendDacpCommand("nextitem"s); });
    connect(m_miniPlayer->PlayPauseButton(), &QAbstractButton::clicked, this, &MainDlg::OnPlayPauseClicked);

    // back to the main window
    connect(m_miniPlayer, &ui::MiniPlayer::OpenRequested, this, [this]()
        {
            m_miniPlayerManual = false;
            OnActivateWindow();
        });

    // "Hide the mini player": until the main window is back
    connect(m_miniPlayer, &ui::MiniPlayer::HideRequested, this, [this]()
        {
            m_miniPlayerManual = false;
            m_miniPlayerDismissed = true;
            UpdateMiniPlayer();

            if (m_isHidden && !CanHideToTray())
            {
                // nothing would be left to bring Sonora Play back
                showMinimized();
            }
        });

    // dragged into another corner
    connect(m_miniPlayer, &ui::MiniPlayer::CornerChanged, this, [this](ui::ScreenCorner corner)
        {
            const int value = static_cast<int>(corner);
            VariantValue::Key("MiniPlayerCorner").Set(m_config, value);
            m_appliedSettings.miniPlayerCorner = value;

            if (m_settingsDlg)
            {
                m_settingsDlg->SetMiniPlayerCorner(value);
            }
            PersistSettings();
        });
    UpdateNowPlaying();

    // its native window now: it appears at once later
    m_miniPlayer->ensurePolished();
    (void)m_miniPlayer->winId();

    m_miniPlayerWatch = new QTimer(this);
    m_miniPlayerWatch->setInterval(2000);
    connect(m_miniPlayerWatch, &QTimer::timeout, this, &MainDlg::KeepMiniPlayerOnScreen);
    m_miniPlayerWatch->start();
}

// GUI thread: Windows may hide or minimize the mini player behind Qt's back (e.g. "Show desktop"): it's shown again
void MainDlg::KeepMiniPlayerOnScreen()
{
    if (!m_miniPlayer || !m_miniPlayer->isVisible() || m_dialogClosed)
    {
        return;
    }
    const HWND hwnd = reinterpret_cast<HWND>(m_miniPlayer->winId());

    if (::IsIconic(hwnd) || !::IsWindowVisible(hwnd))
    {
        spdlog::debug("the mini player has been hidden by Windows: shown again");
        ::ShowWindow(hwnd, SW_SHOWNOACTIVATE);
        ::SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
}

bool MainDlg::IsMiniPlayerEnabled() const
{
    return VariantValue::Key("MiniPlayer").TryGet<bool>(m_config).value_or(true);
}

// GUI thread: shows the mini player, or hides it
//  - the button "Mini player" (or the tray menu): until the main window is back
//  - by itself, while a sender is connected: when the main window is minimized (or in the tray), or always
void MainDlg::UpdateMiniPlayer()
{
    if (!m_miniPlayer)
    {
        return;
    }
    MiniPlayerPolicy::State state;
    state.enabled = IsMiniPlayerEnabled() && !m_dialogClosed && !m_shutdownDone;
    state.mode = static_cast<MiniPlayerPolicy::Mode>(std::clamp(VariantValue::Key("MiniPlayerMode").TryGet<int>(m_config).value_or(0), 0, 2));
    state.requested = m_miniPlayerManual;
    state.dismissed = m_miniPlayerDismissed;
    state.session = !ShownClient().isEmpty();
    state.mainHidden = m_isHidden || isMinimized() || !isVisible();

    const bool show = MiniPlayerPolicy::ShouldShow(state);
    if (m_view)
    {
        m_view->MiniPlayerButton()->setVisible(IsMiniPlayerEnabled());
    }
    if (show && !m_miniPlayer->isVisible())
    {
        m_miniPlayer->PlaceInCorner(false);
        m_miniPlayer->show();
    }
    else if (!show && m_miniPlayer->isVisible())
    {
        m_miniPlayer->hide();
    }
}

// the button "Mini player": the main window goes, the mini player comes
void MainDlg::OnMiniPlayer()
{
    if (m_dialogClosed || !m_miniPlayer)
    {
        return;
    }
    if (!IsMiniPlayerEnabled())
    {
        // (the tray menu offers it anyway: the setting is switched on)
        VariantValue::Key("MiniPlayer").Set(m_config, true);
        m_appliedSettings.miniPlayer = true;
        PersistSettings();
    }
    m_miniPlayerManual = true;
    m_miniPlayerDismissed = false;
    ShowMiniPlayerInstead();
}

void MainDlg::ShowMiniPlayerInstead()
{
    StoreWindowGeometry(false);
    UpdateMiniPlayer();

    // (the mini player brings it back)
    hide();
    UpdateMiniPlayer();
}

// the menu of the window (right click, F10): everything that isn't a button, with the shortcuts
void MainDlg::CreateMoreMenu()
{
    m_moreMenu = new QMenu(this);

    const auto add = [this](ui::Glyph glyph, const QString& text, const QList<QKeySequence>& shortcuts, auto slot) -> QAction*
    {
        QAction* action = m_moreMenu->addAction(ui::Icons::Icon(glyph), text);
        action->setShortcuts(shortcuts);
        action->setShortcutContext(Qt::WindowShortcut);
        connect(action, &QAction::triggered, this, slot);

        // (the shortcuts work in the main window, also while the menu is closed)
        addAction(action);
        return action;
    };
    add(ui::Glyph::Gear, GetString(StringID::BUTTON_SETTINGS), { QKeySequence(Qt::CTRL | Qt::Key_Comma) }, &MainDlg::OnOptions);
    add(ui::Glyph::Equalizer, GetString(StringID::BUTTON_SOUND_EQ), { QKeySequence(Qt::CTRL | Qt::Key_E) }, &MainDlg::OnSound);
    add(ui::Glyph::MiniPlayer, GetString(StringID::BUTTON_MINI_PLAYER), { QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_M) }, &MainDlg::OnMiniPlayer);
    m_moreMenu->addSeparator();
    add(ui::Glyph::MinimizeToTray, GetString(StringID::MENU_MINIMIZE), { QKeySequence(Qt::CTRL | Qt::Key_M) }, &MainDlg::Minimize);
    add(ui::Glyph::InfoCircle, GetString(StringID::MENU_ABOUT), { QKeySequence(Qt::Key_F1) }, &MainDlg::OnAbout);
    add(ui::Glyph::Warning, GetString(StringID::REPORT_PROBLEM), {}, &MainDlg::OnReportProblem);
    m_moreMenu->addSeparator();

    // (Ctrl+Q is shown in the menu, Ctrl+F4 and Ctrl+W work as before)
    QList<QKeySequence> quitShortcuts{ QKeySequence(Qt::CTRL | Qt::Key_Q) };
    quitShortcuts.append(QKeySequence::keyBindings(QKeySequence::StandardKey::Close));
    add(ui::Glyph::Power, GetString(StringID::MENU_QUIT), quitShortcuts, &MainDlg::OnQuit);

    // the menu bar is gone: F10 and the mnemonics of its menus ("&File", ...) open the menu
    const auto addOpener = [this](const QKeySequence& sequence)
    {
        if (!sequence.isEmpty())
        {
            auto* shortcut = new QShortcut(sequence, this);
            connect(shortcut, &QShortcut::activated, this, [this]()
                {
                    // below the button "Settings"
                    QWidget* anchor = m_view ? static_cast<QWidget*>(m_view->SettingsButton()) : this;
                    ShowMoreMenu(anchor->mapToGlobal(QPoint(0, anchor->height() + 4)), true);
                });
        }
    };
    addOpener(QKeySequence(Qt::Key_F10));

    for (const int id : { StringID::MENU_FILE, StringID::MENU_EDIT, StringID::MENU_HELP })
    {
        addOpener(QKeySequence::mnemonic(GetString(id)));
    }
}

void MainDlg::ShowMoreMenu(const QPoint& globalPos, bool byKeyboard)
{
    if (!m_moreMenu || m_dialogClosed)
    {
        return;
    }
    m_moreMenu->ensurePolished();

    if (byKeyboard)
    {
        const auto actions = m_moreMenu->actions();

        if (!actions.isEmpty())
        {
            m_moreMenu->setActiveAction(actions.front());
        }
    }
    // (the menu has a transparent margin for its shadow, except in high contrast mode)
    const int shadow = ui::Theme::Instance().IsHighContrast() ? 0 : ui::Style::MenuShadow;
    m_moreMenu->popup(globalPos - QPoint(shadow, shadow));
}

void MainDlg::contextMenuEvent(QContextMenuEvent* event)
{
    const bool byKeyboard = event->reason() == QContextMenuEvent::Keyboard;
    QPoint pos = event->globalPos();

    if (byKeyboard && m_view)
    {
        QWidget* anchor = m_view->SettingsButton();
        pos = anchor->mapToGlobal(QPoint(0, anchor->height() + 4));
    }
    ShowMoreMenu(pos, byKeyboard);
    event->accept();
}

void MainDlg::UpdateMultimediaControlAccessibleNames()
{
    const QString playPause = GetString(m_isPlaying.load() ? StringID::ACCESSIBLE_PAUSE : StringID::ACCESSIBLE_PLAY);

    if (m_view)
    {
        m_view->PreviousButton()->setAccessibleName(GetString(StringID::ACCESSIBLE_PREV_TRACK));
        m_view->NextButton()->setAccessibleName(GetString(StringID::ACCESSIBLE_NEXT_TRACK));
        m_view->PlayPauseButton()->setAccessibleName(playPause);
    }
    if (m_miniPlayer)
    {
        m_miniPlayer->PlayPauseButton()->setAccessibleName(playPause);
    }
}

// GUI thread: the status line ("Ready · Living room", "Playing from iPhone", ...)
void MainDlg::UpdateStatus()
{
    if (!m_view)
    {
        return;
    }
    using Status = ui::TurntableView::Status;

    if (const QString client = ShownClient(); !client.isEmpty())
    {
        if (m_isPlaying)
        {
            m_view->SetStatus(Status::Playing, GetString(StringID::STATUS_PLAYING_FROM).arg(client));
        }
        else if (IsPaused())
        {
            m_view->SetStatus(Status::Connected, GetString(StringID::STATUS_PAUSED) + QStringLiteral(" \u00B7 ") + client);
        }
        else
        {
            m_view->SetStatus(Status::Connected, GetString(StringID::STATUS_CONNECTED) + client);
        }
        return;
    }
    shared_ptr<RaopServer> raopServer;
    {
        const lock_guard<mutex> guard(m_mtx);
        raopServer = m_raopServer;
    }
    if (raopServer && raopServer->GetErrorCode() == ERROR_SUCCESS)
    {
        m_view->SetStatus(Status::Ready, GetString(StringID::STATUS_READY) + QStringLiteral(" \u00B7 ") +
            QString::fromStdString(VariantValue::Key("APname").Get<string>(m_config)));
    }
    else if (!raopServer)
    {
        m_view->SetStatus(Status::Starting, GetString(StringID::STATUS_STARTING));
    }
    else
    {
        m_view->SetStatus(Status::Error, QString::fromStdWString(ErrorToString(raopServer->GetErrorCode())));
    }
}

// GUI thread: the sender shown, connected or paused with its session ended (empty: none)
QString MainDlg::ShownClient() const
{
    return !m_connectedClient.isEmpty() ? m_connectedClient : m_heldClient;
}

// GUI thread: paused, i.e. the sender has played and can play on (not: connected, but nothing has played yet)
bool MainDlg::IsPaused() const
{
    return !m_isPlaying && (!m_heldClient.isEmpty() || (!m_connectedClient.isEmpty() && m_playedInSession));
}

// GUI thread: no sender to show any more
void MainDlg::ClearSession()
{
    if (m_heldTimer)
    {
        m_heldTimer->stop();
    }
    m_heldClient.clear();
    m_playedInSession = false;
    m_expectedPlaying.reset();

    m_labelTotalTimeTitleInfo->SetValue(0, 0);
    m_view->SetProgress(0, 0, TimeLabel::undefinedTimeLabel);
    m_view->SetSession(!m_connectedClient.isEmpty());

    if (m_miniPlayer)
    {
        m_miniPlayer->SetSession(!m_connectedClient.isEmpty());
        m_miniPlayer->SetProgress(std::nullopt);
    }
    // the sender has gone: no stale track info in the window, the mini player and the media overlay
    m_multimediaStateReceiver->OnUpdateSessionState(false);
    OnDmapInfo({}, {}, {});
    OnShowAdArt();

    UpdateStatus();
    UpdateVolumeLevel();
    UpdatePlayPauseGlyphs(m_remoteControlAvailable);
    UpdateMiniPlayer();
}

// GUI thread: the track (or the sender, without track info) and the album art, in the window and the mini player
void MainDlg::UpdateNowPlaying()
{
    const bool metaInfo = !VariantValue::Key("NoMetaInfo").TryGet<bool>(m_config).value_or(false);

    const lock_guard<recursive_mutex> guard(m_mtxTitleInfo);

    QString title;
    QString artist;
    QString album;

    if (metaInfo && (!m_strCurrentTrack.isEmpty() || !m_strCurrentArtist.isEmpty() || !m_strCurrentAlbum.isEmpty()))
    {
        title = m_strCurrentTrack;
        artist = m_strCurrentArtist;
        album = m_strCurrentAlbum;

        // without a title: the artist (or the album) moves up
        if (title.isEmpty())
        {
            title = !artist.isEmpty() ? std::exchange(artist, QString{}) : std::exchange(album, QString{});
        }
    }
    else
    {
        title = ShownClient().isEmpty() ? QStringLiteral("AirPlay") : ShownClient();
    }
    const QImage art = metaInfo ? m_currentArt : QImage{};

    if (m_view)
    {
        m_view->SetTrack(title, artist, album);
        m_view->SetArtwork(art);
    }
    if (m_miniPlayer)
    {
        const QString client = ShownClient();

        if (client.isEmpty())
        {
            m_miniPlayer->SetTrack(GetString(StringID::NOW_PLAYING_WAITING), QString::fromStdString(VariantValue::Key("APname").Get<string>(m_config)));
        }
        else
        {
            QString subtitle = !artist.isEmpty() ? artist : album;

            if (subtitle.isEmpty() && title != client)
            {
                subtitle = client;
            }
            if (IsPaused())
            {
                // "Paused · Artist": at a glance, without the window
                subtitle = subtitle.isEmpty() ? GetString(StringID::STATUS_PAUSED) :
                    GetString(StringID::STATUS_PAUSED) + QStringLiteral(" \u00B7 ") + subtitle;
            }
            m_miniPlayer->SetTrack(title, subtitle);
        }
        m_miniPlayer->SetArtwork(art);
    }
}

// GUI thread: the level of the sender's volume ("Volume": -30000..0, -144000: muted)
void MainDlg::UpdateVolumeLevel()
{
    if (!m_view)
    {
        return;
    }
    if (m_connectedClient.isEmpty())
    {
        m_view->SetVolume({});
        return;
    }
    const auto volume = VariantValue::Key("Volume").TryGet<int64_t>(m_config);

    if (!volume.has_value())
    {
        m_view->SetVolume({});
        return;
    }
    m_view->SetVolume(Volume::LevelFromVolume(volume.value()));
}

void MainDlg::ConfigureSystemTray()
{
    // consider system which support a "tray", only
    if (QSystemTrayIcon::isSystemTrayAvailable())
    {
        if (!m_systemTray)
        {
            QPointer<QMenu> trayIconMenu = new QMenu(GetString(StringID::MENU_FILE), this);
            if (WinToast::isCompatible() && VariantValue::Key("UseWinToast").TryGet<bool>(m_config).value_or(true))
            {
                WinToast::instance()->setAppName(AppInfo::NameW);
                WinToast::instance()->setAppUserModelId(AppInfo::AppUserModelId);

                {
                    // Toasts of a desktop app need a Start menu shortcut with our AppUserModelID.
                    // The installer may have created it for all users already ("Sonora Play.lnk").
                    const auto expand = [](const wstring& pathTemplate) -> wstring
                    {
                        wstring path;
                        const DWORD size = ::ExpandEnvironmentStringsW(pathTemplate.c_str(), nullptr, 0);

                        if (size > 0)
                        {
                            path.resize(size);

                            if (::ExpandEnvironmentStringsW(pathTemplate.c_str(), path.data(), size) == size)
                            {
                                path.resize(size - 1); // drop terminating null
                            }
                            else
                            {
                                path.clear();
                            }
                        }
                        return path;
                    };
                    const wstring shortcutName = wstring(L"\\Microsoft\\Windows\\Start Menu\\Programs\\") + AppInfo::NameW + L".lnk";
                    const wstring userShortcut = expand(L"%APPDATA%" + shortcutName);
                    const wstring commonShortcut = expand(L"%ProgramData%" + shortcutName);

                    const auto exists = [](const wstring& path) -> bool
                    {
                        return !path.empty() && ::GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
                    };

                    if (!userShortcut.empty() && !exists(userShortcut) && !exists(commonShortcut))
                    {
                        WinToast::instance()->createShortcut();
                    }
                }
                // must be set after createShortcut(), which refuses to create a link unless the policy is SHORTCUT_POLICY_REQUIRE_CREATE
                WinToast::instance()->setShortcutPolicy(WinToast::SHORTCUT_POLICY_IGNORE);

                if (!WinToast::instance()->initialize())
                {
                    spdlog::error("failed to initialize WinToast");
                }
                else
                {
                    m_bUseWinToast = true;
                    spdlog::debug("WinToast successfully initialized");
                }
            }
            else
            {
                spdlog::info("WinToast is not compatible with your system");
            }
            connect(trayIconMenu, &QMenu::aboutToHide, [this]()
                {
                    m_timepointTrayContextMenuClosed = chrono::steady_clock::now();
                });

            trayIconMenu->addAction(ui::Icons::Icon(ui::Glyph::Window), GetString(StringID::MENU_SHOW_APP_WINDOW), [this]()
                {
                    PrepareShowWindow();
                    setWindowState(Qt::WindowNoState);
                    
                    // force a hide/show sequence
                    hide();
                    show();
                    activateWindow();
                });

            trayIconMenu->addAction(ui::Icons::Icon(ui::Glyph::MiniPlayer), GetString(StringID::BUTTON_MINI_PLAYER), this, &MainDlg::OnMiniPlayer);

            // (shown once an update is ready)
            m_trayUpdateAction = trayIconMenu->addAction(ui::Icons::Icon(ui::Glyph::Update), QString{}, this, [this]()
                {
                    if (m_updatePending)
                    {
                        FinishUpdate();
                    }
                    else
                    {
                        StartUpdate(m_updateVersion);
                    }
                });
            m_trayUpdateAction->setVisible(false);

            if (QSystemTrayIcon::supportsMessages())
            {
                m_trayTrackInfoAction = trayIconMenu->addAction(GetString(StringID::MENU_SHOW_TRACK_INFO_IN_TRAY), [this]()
                    {
                        const bool trayTrackInfo = !VariantValue::Key("TrayTrackInfo").TryGet<bool>(m_config).value_or(false);
                        VariantValue::Key("TrayTrackInfo").Set(m_config, trayTrackInfo);
                        m_appliedSettings.trayTrackInfo = trayTrackInfo;
                        m_trayTrackInfoAction->setChecked(trayTrackInfo);
                        UpdateTrayToolTip();
                        PersistSettings();
                    });
                m_trayTrackInfoAction->setCheckable(true);
                m_trayTrackInfoAction->setChecked(VariantValue::Key("TrayTrackInfo").TryGet<bool>(m_config).value_or(false));
            }
            trayIconMenu->addSeparator();
            trayIconMenu->addAction(ui::Icons::Icon(ui::Glyph::Equalizer), GetString(StringID::BUTTON_SOUND_EQ), this, &MainDlg::OnSound);
            trayIconMenu->addAction(ui::Icons::Icon(ui::Glyph::Gear), GetString(StringID::BUTTON_SETTINGS), this, &MainDlg::OnOptions);
            trayIconMenu->addSeparator();
            trayIconMenu->addAction(ui::Icons::Icon(ui::Glyph::Power), GetString(StringID::MENU_QUIT), this, &MainDlg::OnQuit);

            m_systemTray = new QSystemTrayIcon(this);
            m_systemTray->setContextMenu(trayIconMenu);
            m_systemTray->setIcon(m_iconApp);
            m_systemTray->setToolTip(ToQString(AppInfo::Name));
            trayIconMenu->setDefaultAction(trayIconMenu->actions().at(0));

            // a click on a tray message (without WinToast): e.g. "update available"
            connect(m_systemTray, &QSystemTrayIcon::messageClicked, this, [this]()
                {
                    if (!m_trayMessageUrl.isEmpty())
                    {
                        OnOpenUrl(m_trayMessageUrl);
                    }
                    else
                    {
                        OnActivateWindow();
                    }
                });

            connect(m_systemTray, &QSystemTrayIcon::activated, [this](QSystemTrayIcon::ActivationReason reason)
                {
                    // a "Trigger" toggles between "hidden" and "showing" state
                    if (reason == QSystemTrayIcon::Trigger)
                    {
                        const auto diff = chrono::steady_clock::now() - m_timepointTrayContextMenuClosed;

                        // Windows bug: dismissing the Tray-Context menu leads to a "QSystemTrayIcon::Trigger" (which is wrong).
                        // So, we're investigating the case "Tray-Context menu dismissed" ourselves.
                        if (diff > 0ms && diff <= 500ms)
                        {
                            // the tray context had been closed previously. So, it's likely
                            // that is *not* a valid "Trigger"
                            return;
                        }
                        if (!m_isHidden)
                        {
                            // hide the main dialog
                            hide();
                        }
                        else
                        {
                            PrepareShowWindow();

                            // show the main dialog
                            setWindowState(Qt::WindowNoState);
                            show();
                            activateWindow();
                        }
                    }
                });
        }
        if (VariantValue::Key("TrayIcon").TryGet<bool>(m_config).value_or(true))
        {
            m_systemTray->show();
        }
        else
        {
            m_systemTray->hide();
        }
    }
}

// runs on m_raopWorker (serialized with the RAOP service (re-)starts)
void MainDlg::ConfigureDacpBrowser()
{
     // enable/disable DACP browser according to config
    const bool enabled = !VariantValue::Key("NoMediaControl").TryGet<bool>(m_config).value_or(false);

    DnsHandlePtr dacpBrowser;
    bool hasBrowser = false;

    {
        const lock_guard<mutex> guard(m_mtx);

        if (m_dialogClosed)
        {
            return;
        }
        hasBrowser = static_cast<bool>(m_dacpBrowser);
    }

    if (enabled && !hasBrowser)
    {
        dacpBrowser = m_dnsSD->BrowseForService("_dacp._tcp", this);

        if (!dacpBrowser->Succeeded())
        {
            spdlog::error("Main Dialog: failed to start DACP Browser with code: {}", dacpBrowser->ErrorCode());

            if (!m_isHidden && !m_dialogClosed)
            {
                emit ShowMessage(StringID::FAILED_TO_START_DACP_BROWSER);
            }
        }
        else
        {
            spdlog::info("Main Dialog: succeeded to start DACP Browser");

            const lock_guard<mutex> guard(m_mtx);

            if (!m_dialogClosed)
            {
                dacpBrowser.swap(m_dacpBrowser);
            }
        }
        // (a browser which wasn't taken over is stopped when leaving)
    }
    else if (!enabled && hasBrowser)
    {
        map<uint64_t, DacpServicePtr> mapDacpService;

        {
            const lock_guard<mutex> guard(m_mtx);
            dacpBrowser.swap(m_dacpBrowser);
            mapDacpService.swap(m_mapDacpService);
        }
        dacpBrowser.reset();
        mapDacpService.clear();
        spdlog::info("Main Dialog: stopped DACP Browser");

        if (!m_dialogClosed)
        {
            emit UpdateMMState();
        }
    }
}

QString MainDlg::GetString(int id) const
{
    return GetLanguageManager(m_config)->GetString(id).c_str();
}

// Queues a remote command: returns immediately, the commands are sent in order on m_dacpCommandQueue.
// (May be called on any thread, e.g. the keyboard hook thread or a SMTC event thread.)
void MainDlg::SendDacpCommand(const string& cmd, const char* source)
{
    if (m_dialogClosed)
    {
        return;
    }
    // (who pauses the music: the user in the window, a key, or Windows on behalf of another app)
    spdlog::info("Remote command to the sender: {} (asked by {})", cmd, source ? source : "?");

    // don't let the commands pile up, if the sender doesn't respond
    if (m_dacpCommandQueue.size() >= 8)
    {
        spdlog::debug("Main Dialog: dropping remote command {}, too many pending commands", cmd);
        return;
    }
    m_dacpCommandQueue.emplace_back([this, cmd]() -> void
        {
            SendDacpCommandSync(cmd);
        });
}

//
// https://openairplay.github.io/airplay-spec/audio/remote_control.html
//
// Blocks for up to ~600ms: never call this on the GUI thread or the keyboard hook thread.
//
void MainDlg::SendDacpCommandSync(const string& cmd)
{
    unique_lock<mutex> sync(m_mtx);

    if (m_currentDacpID.airPlay2 && m_currentDacpID.id)
    {
        // AirPlay 2 senders are remote controlled through the session's event channel
        auto raopServer = m_raopServer;
        sync.unlock();

        if (!raopServer)
        {
            return;
        }
        try
        {
            auto asyncSendCommand = async(launch::async, [raopServer = std::move(raopServer), cmd]() -> void
                {
                    const bool ok = raopServer->SendAirPlay2Command(cmd);
                    spdlog::debug("SendAirPlay2Command({}) result: {}", cmd, ok);
                });
            if (asyncSendCommand.wait_for(300ms) == future_status::timeout)
            {
                sync.lock();
                m_listAsyncOperations.emplace_back(std::move(asyncSendCommand));
            }
        }
        catch (const exception& e)
        {
            spdlog::error("Main Dialog: failed to SendAirPlay2Command({}): {}", cmd, e.what());
        }
        return;
    }
    auto entry = m_mapDacpService.find(m_currentDacpID.id);

    if (entry != m_mapDacpService.end())
    {
        DacpID dacpID;

        try
        {
            dacpID = m_currentDacpID;
        }
        catch (...)
        {
            return;
        }
        auto dacpService = entry->second;
        sync.unlock();

        const uint16_t port = dacpService->GetPort(300);

        if (port)
        {
            dacpID.port = port;

            try
            {
                auto asyncSendDacpCommand = async(launch::async, [this, cmd, dacpID = std::move(dacpID),
                    dacpService = std::move(dacpService)]() -> void
                    {
                        int status = RaopServer::SendDacpCommand(dacpID, cmd);
                        spdlog::debug("SendDacpCommand({}) result: {}", cmd, status);

                        if (status == -1)
                        {
                            // connection error
                            try
                            {
                                // the DACP port may have changed so we
                                // try to re-resolve the service
                                dacpService->Resolve();

                                auto copyDacpID = dacpID;
                                copyDacpID.port = dacpService->GetPort(500);

                                if (copyDacpID.port)
                                {
                                    unique_lock<mutex> sync(m_mtx);

                                    if (copyDacpID.id != m_currentDacpID.id)
                                    {
                                        // current dacpID has changed meanwhile -> do nothing
                                        return;
                                    }
                                    sync.unlock();

                                    status = RaopServer::SendDacpCommand(copyDacpID, cmd);
                                    spdlog::debug("retried SendDacpCommand({}) result: {}", cmd, status);
                                }
                                else
                                {
                                    spdlog::debug("retried SendDacpCommand({}) timed out", cmd);
                                    return;
                                }
                            }
                            catch (...)
                            {
                                return;
                            }
                        }
                        // Forbidden?
                        else if (status == 403)
                        {
                            unique_lock<mutex> sync(m_mtx);

                            if (m_currentDacpID.id == dacpID.id)
                            {
                                // clear current DACP id and update MM status
                                m_currentDacpID.id = 0;
                                sync.unlock();

                                try
                                {
                                    emit UpdateMMState();
                                }
                                catch (const exception& e)
                                {
                                    spdlog::error("failed to emit UpdateMMState: {}", e.what());
                                }
                            }
                        }
                    });
                if (asyncSendDacpCommand.wait_for(300ms) == future_status::timeout)
                {
                    sync.lock();
                    m_listAsyncOperations.emplace_back(std::move(asyncSendDacpCommand));
                }
            }
            catch (const exception& e)
            {
                spdlog::error("Main Dialog: failed to SendDacpDommand({}): {}", cmd, e.what());
            }
        }
    }
    else
    {
        spdlog::info("Main Dialog: could not SendDacpDommand({}): found no remote DACP server for ID {}", cmd, m_currentDacpID.id);
    }
}

// Callback sent by RAOP service: "service created"
void MainDlg::OnCreateRaopService(bool success) noexcept
{
    try
    {
        if (!success)
        {
            // inform the user that we've failed to create the service
            spdlog::debug("Main Dialog: emitting RAOP Service check ShowMessage");

            if (!m_dialogClosed)
            {
                emit ShowMessage(StringID::TROUBLE_SHOOT_RAOP_SERVICE);
            }
        }
        else
        {
            ShowStatus(GetString(StringID::STATUS_READY));
        }
        spdlog::debug("Main Dialog: RAOP Service created: {}", success);
    }
    catch (const exception& e)
    {
        spdlog::error("failed show status: {}", e.what());
    }
}

// Callback sent by RAOP service: DMAP info arrived
void MainDlg::OnSetCurrentDmapInfo(DmapInfo&& dmapInfo) noexcept
{
    try
    {
        ShowDmapInfo(dmapInfo.album.c_str(), dmapInfo.track.c_str(), dmapInfo.artist.c_str());
    }
    catch (const exception& e)
    {
        spdlog::error("failed to ShowDmapInfo: {}", e.what());
    }
}

// Callback sent by RAOP service: image info arrived
void MainDlg::OnSetCurrentImage(const char* data, size_t dataLen, string&& imageType) noexcept
{
    try
    {
        spdlog::debug("OnSetCurrentImage: {}", imageType);
        
        ImageQueueItemPtr item;
        uint64_t timePointShowAlbumArt = 0;

        if (imageType == "NONE"s)
        {
            // show standard image with a slight delay (2 seconds)
            item = make_unique<ImageQueueItem>(QByteArray{}, std::move(imageType));
            
            // setup a delay timer
            timePointShowAlbumArt = ((uint64_t) ::time(NULL)) + 2ull;
        }
        else
        {
#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
            item = make_unique<ImageQueueItem>(QByteArray{ data, (int)(dataLen) }, std::move(imageType));
#else
            item = make_unique<ImageQueueItem>(QByteArray{ data, (qsizetype)(dataLen) }, std::move(imageType));
#endif
        }
        {
            const lock_guard<mutex> guard(m_mtx);
            
            // queue the image item
            m_imageQueue.emplace_back(std::move(item));

            // set/reset the timer
            m_timePointShowAlbumArt = timePointShowAlbumArt;
        }
        if (timePointShowAlbumArt == 0)
        {
            // call Qt slot immediately, if we have a real album art image
            ShowAlbumArt();
        }
    }
    catch (const exception& e)
    {
        spdlog::error("failed to ShowAlbumArt: {}", e.what());
    }
}

// Callback sent by RAOP service: DACP remote control announced
void MainDlg::OnSetCurrentDacpID(DacpID&& dacpID) noexcept
{
    spdlog::info("Main Dialog: OnSetCurrentDacpID {:X}, {}. From IP: {}", dacpID.id, dacpID.activeRemote, dacpID.remoteIP);

    bool bPostNewState = false;
    
    {
        // store the announced id as "current DacpID"
        const lock_guard<mutex> guard(m_mtx);
        m_currentDacpID = std::move(dacpID);

        if (m_currentDacpID.id == 0 || m_currentDacpID.airPlay2 || m_mapDacpService.find(m_currentDacpID.id) != m_mapDacpService.end())
        {
            bPostNewState = true;
        }
    }
    if (bPostNewState && !m_dialogClosed)
    {
        try
        {
            emit UpdateMMState();
        }
        catch (const exception& e)
        {
            spdlog::error("failed to emit UpdateMMState: {}", e.what());
        }
    }
}

// Callback sent by DACP browser: a DACP server registered/unregistered
void MainDlg::OnDNSServiceBrowseReply(
    bool registered,
    uint32_t interfaceIndex,
    const char* servicename,
    const char* regtype,
    const char* replydomain) noexcept
{
    if (servicename)
    {
        try
        {
            string	serviceName{ servicename };
            const uint64_t dacpID = HexToInteger(serviceName);

            if (registered)
            {
                string	regType{ regtype ? regtype : ""s };
                string	replyDomain{ replydomain ? replydomain : ""s };

                spdlog::info("Main Dialog: OnDNSServiceBrowseReply registered: {}.{}{}", serviceName, regType, replydomain);

                // try to lookup an existing entry
                DacpServicePtr dacpService;

                {
                    const lock_guard<mutex> guard(m_mtx);
                    auto entry = m_mapDacpService.find(dacpID);

                    if (entry != m_mapDacpService.end())
                    {
                        dacpService = entry->second;
                    }
                }
                if (dacpService)
                {
                    if (!dacpService->IsResolved())
                    {
                        spdlog::debug("Main Dialog: {} is currently resolving, so we don't need to register a new entry", serviceName);
                        return;
                    }
                    dacpService.reset();
                }
                assert(!dacpService);

                // create new item which we will insert into the map
                dacpService = make_shared<DacpService>(m_dnsSD, interfaceIndex,
                    std::move(serviceName),
                    std::move(regType),
                    std::move(replyDomain));

                {
                    unique_lock<mutex> sync(m_mtx);

                    if (!m_dialogClosed)
                    {
                        dacpService.swap(m_mapDacpService[dacpID]);

                        if (dacpID == m_currentDacpID.id)
                        {
                            sync.unlock();

                            try
                            {
                                emit UpdateMMState();
                            }
                            catch (const exception& e)
                            {
                                spdlog::error("failed to emit UpdateMMState: {}", e.what());
                            }
                        }
                    }
                }
            }
            else
            {
                spdlog::info("Main Dialog: OnDNSServiceBrowseReply unregistered: {}", serviceName);

                auto asyncRemove = async(launch::async, [this](const uint64_t dacpID) -> void
                    {
                        DacpServicePtr	dacpService;

                        {
                            const lock_guard<mutex> guard(m_mtx);
                            auto e = m_mapDacpService.find(dacpID);

                            if (e != m_mapDacpService.end())
                            {
                                dacpService = std::move(e->second);
                                m_mapDacpService.erase(e);
                                spdlog::debug("removed DACP service {:X} from map", dacpID);
                            }
                        }
                        if (dacpService)
                        {
                            dacpService.reset();

                            if (!m_dialogClosed)
                            {
                                try
                                {
                                    emit UpdateMMState();
                                }
                                catch (const exception& e)
                                {
                                    spdlog::error("failed to emit UpdateMMState: {}", e.what());
                                }
                            }
                        }
                    }, dacpID);

                if (asyncRemove.wait_for(100ms) == future_status::timeout)
                {
                    const lock_guard<mutex> guard(m_mtx);
                    m_listAsyncOperations.emplace_back(std::move(asyncRemove));
                }
            }
        }
        catch (const exception& e)
        {
            spdlog::error("OnDNSServiceBrowseReply failed: {}", e.what());
        }
    }
}

// Widget slot: ShowMessage
void MainDlg::OnShowMessage(int text)
{
    if (text == StringID::RECONFIG_RAOP_SERVICE)
    {
        RestartRaopService();
    }
    else
    {
        spdlog::debug("Main Dialog: showing MessageBox: {}", GetLanguageManager(m_config)->GetString(text));
        ShowMessageBox(m_config, text, this);
    }
}

// GUI thread: requests a restart of the RAOP service with the current config
void MainDlg::RestartRaopService()
{
    if (m_dialogClosed)
    {
        return;
    }
    bool serviceWasStreaming = false;

    {
        // disable the RAOP service, so that no new clients can connect
        // while we're restarting the RAOP service
        shared_ptr<RaopServer> raopServer;
        {
            const lock_guard<mutex> guard(m_mtx);
            raopServer = m_raopServer;
        }
        serviceWasStreaming = raopServer && raopServer->EnableServer(false);
    }
    if (serviceWasStreaming)
    {
        // inform the user that the current playing stream will be interrupted
        ShowMessageBox(m_config, StringID::RECONFIG_RAOP_SERVICE, this);

        if (m_dialogClosed)
        {
            // the app has been closed while the message box was open
            return;
        }
    }
    spdlog::info("restarting the RAOP service...");

    // Coalesce the requests: a restart, which hasn't begun yet, picks up the current config anyway.
    // The restarts run on a single worker, so two services never publish the same name at once.
    if (!m_raopRestartPending.exchange(true))
    {
        m_raopWorker.emplace_back([this]() -> void
            {
                RunRaopServiceRestart();
            });
    }
}

// runs on m_raopWorker
void MainDlg::RunRaopServiceRestart() noexcept
{
    try
    {
        // requests from now on need another run
        m_raopRestartPending = false;

        shared_ptr<RaopServer> raopServer;

        {
            const lock_guard<mutex> guard(m_mtx);

            if (m_dialogClosed)
            {
                return;
            }
            raopServer.swap(m_raopServer);
        }
        // terminate the old service (unpublishes it)
        raopServer.reset();

        if (m_dialogClosed)
        {
            return;
        }

        // now, we can safely change the DnsSD method
        m_dnsSD->SetForceNative(VariantValue::Key("ForceNativeDnsSD").TryGet<bool>(m_config).value_or(false));

        // start new service with the current config
        raopServer = make_shared<RaopServer>(m_config, m_dnsSD, this);

        {
            const lock_guard<mutex> guard(m_mtx);

            if (!m_dialogClosed)
            {
                raopServer.swap(m_raopServer);
            }
        }
        // if we've been closed meanwhile, the new service is terminated right here
        raopServer.reset();
    }
    catch (const exception& e)
    {
        spdlog::error("failed to (re-)start the RAOP service: {}", e.what());
    }
    catch (...)
    {
        spdlog::error("failed to (re-)start the RAOP service");
    }
}

// Widget slot: UpdateMMState
bool MainDlg::IsRemoteControlAvailable() const
{
    // m_mtx must be held
    // (with media control switched off, the buttons stay disabled, also for AirPlay 2)
    return m_mediaControlEnabled && m_currentDacpID.id != 0 &&
        (m_currentDacpID.airPlay2 || m_mapDacpService.find(m_currentDacpID.id) != m_mapDacpService.end());
}

// true, if Windows routes the media keys to us via the SystemMediaTransportControls
bool MainDlg::IsSystemMediaControlActive() const noexcept
{
    return m_multimediaStateReceiver && m_multimediaStateReceiver->IsActive();
}

// a sender is connected (AirPlay 1 or 2)
bool MainDlg::HasActiveSession()
{
    shared_ptr<RaopServer> raopServer;
    {
        const lock_guard<mutex> guard(m_mtx);
        raopServer = m_raopServer;
    }
    int duration = 0;
    int position = 0;
    string clientID;

    return raopServer && raopServer->GetProgress(duration, position, clientID);
}

void MainDlg::OnUpdateMMState()
{
    unique_lock<mutex> sync(m_mtx);

    const bool enabled = IsRemoteControlAvailable() && !m_dialogClosed;
    m_remoteControlAvailable = enabled;

    sync.unlock();

    spdlog::debug("OnUpdateMMState {}", enabled);

    m_view->SetRemoteControlAvailable(enabled);

    if (m_miniPlayer)
    {
        m_miniPlayer->SetRemoteControlAvailable(enabled);
    }
    // (e.g. the sender's remote control has been found while music already plays)
    UpdatePlayPauseGlyphs(enabled);
    m_multimediaStateReceiver->OnUpdateMMState(enabled);

    if (!enabled && !m_heldClient.isEmpty())
    {
        // the paused sender can't be resumed from here any more
        spdlog::debug("{} can't be resumed from here any more", m_heldClient.toStdString());
        ClearSession();
    }
}

// "Pause" only while something plays and the sender can be controlled, otherwise "Play" (window and mini player alike)
void MainDlg::UpdatePlayPauseGlyphs(bool remoteControl)
{
    // (just clicked: what the sender is about to do, until it does or 3 seconds have passed)
    if (m_expectedPlaying && m_expectedPlayingDeadline.hasExpired())
    {
        m_expectedPlaying.reset();
    }
    const bool playing = m_expectedPlaying.value_or(m_isPlaying);
    const ui::Glyph glyph = remoteControl && playing ? ui::Glyph::Pause : ui::Glyph::Play;

    if (m_view)
    {
        m_view->PlayPauseButton()->SetGlyph(glyph, true);
    }
    if (m_miniPlayer)
    {
        m_miniPlayer->PlayPauseButton()->SetGlyph(glyph, true);
    }
    UpdateMultimediaControlAccessibleNames();
}

// GUI thread: Play/Pause in the window or the mini player. The sender takes a second or two to follow (and to be
// seen to): the button shows the new state at once.
void MainDlg::OnPlayPauseClicked()
{
    if (!m_remoteControlAvailable)
    {
        return;
    }
    SendDacpCommand("playpause"s);

    const bool playing = m_expectedPlaying && !m_expectedPlayingDeadline.hasExpired() ? *m_expectedPlaying : m_isPlaying.load();
    m_expectedPlaying = !playing;
    m_expectedPlayingDeadline.setRemainingTime(3000);
    UpdatePlayPauseGlyphs(true);

    // (the sender hasn't followed: the button shows the real state again)
    QTimer::singleShot(3100, this, [this]()
        {
            if (!m_dialogClosed)
            {
                UpdatePlayPauseGlyphs(m_remoteControlAvailable);
            }
        });
}

void MainDlg::OnPlayState(bool isPlaying)
{
    unique_lock<mutex> sync(m_mtx);

    const bool wasPlaying = m_isPlaying;
    m_isPlaying = isPlaying;

    const bool enabled = IsRemoteControlAvailable() && !m_dialogClosed;
    m_remoteControlAvailable = enabled;

    sync.unlock();

    if (isPlaying)
    {
        m_playedInSession = true;
    }
    if (m_expectedPlaying == isPlaying)
    {
        // the sender has followed the click
        m_expectedPlaying.reset();
    }
    m_view->SetPlaying(isPlaying);

    if (m_miniPlayer)
    {
        m_miniPlayer->SetPlaying(isPlaying);
    }
    // (after SetPlaying: the same rule for both)
    UpdatePlayPauseGlyphs(enabled);
    UpdateStatus();

    if (wasPlaying != isPlaying)
    {
        // ("Paused" in the mini player)
        UpdateNowPlaying();
        m_multimediaStateReceiver->OnUpdatePlayState(isPlaying);
        OnUpdateTray();
    }
}

void MainDlg::OnDmapInfo(QString album, QString track, QString artist)
{
    const lock_guard<recursive_mutex> guard(m_mtxTitleInfo);

    m_strCurrentArtist = std::move(artist);
    m_strCurrentTrack = std::move(track);
    m_strCurrentAlbum = std::move(album);

    UpdateNowPlaying();
    OnUpdateTray();
}

void MainDlg::OnUpdateTray()
{
    {
        const lock_guard<recursive_mutex> guard(m_mtxTitleInfo);

        if (m_isPlaying)
        {
            if ((!m_strCurrentTrack.isEmpty() || !m_strCurrentArtist.isEmpty()) &&
                (m_strCurrentTrack != m_strCurrentTrackInTray || m_strCurrentArtist != m_strCurrentArtistInTray))
            {
                if (m_bUseWinToast)
                {
                    WinToast::instance()->clear();
                }
                m_strCurrentTrackInTray = m_strCurrentTrack;
                m_strCurrentArtistInTray = m_strCurrentArtist;

                if (m_isHidden)
                {
                    // wait 1000ms to be sure the album art has arrived as well
                    m_timePointShowToastMessage = (chrono::steady_clock::now() + 1000ms).time_since_epoch().count();
                }
            }
        }
        else
        {
            m_strCurrentTrackInTray.clear();
            m_strCurrentArtistInTray.clear();
            m_timePointShowToastMessage = 0;
        }
    }
    UpdateTrayToolTip();
    m_multimediaStateReceiver->OnUpdateTrackInfo();
}

// GUI thread: "Sonora Play", the track (if "Now Playing" is shown in the tray), the sender and the connection
void MainDlg::UpdateTrayToolTip()
{
    if (!m_systemTray)
    {
        return;
    }
    // (Windows cuts tooltips of tray icons after 127 characters)
    constexpr int maxLength = 127;
    QString toolTip = ToQString(AppInfo::Name);

    {
        const lock_guard<recursive_mutex> guard(m_mtxTitleInfo);

        if (m_isPlaying && QSystemTrayIcon::supportsMessages() &&
            VariantValue::Key("TrayTrackInfo").TryGet<bool>(m_config).value_or(false) &&
            (!m_strCurrentTrack.isEmpty() || !m_strCurrentArtist.isEmpty()))
        {
            QString track = m_strCurrentArtist;

            if (!m_strCurrentTrack.isEmpty())
            {
                track += (track.isEmpty() ? QString{} : QStringLiteral(" - ")) + m_strCurrentTrack;
            }
            if (track.length() > 70)
            {
                track = track.left(67) + QStringLiteral("...");
            }
            toolTip += QStringLiteral("\n") + track;
        }
    }
    if (!m_connectedClient.isEmpty())
    {
        toolTip += QStringLiteral("\n") + GetString(StringID::STATUS_CONNECTED) + m_connectedClient;
    }
    const QString connection = ConnectionInfo::Short(m_connectionInfo);

    if (!connection.isEmpty() && toolTip.length() + 1 + connection.length() <= maxLength)
    {
        toolTip += QStringLiteral("\n") + connection;
    }
    if (toolTip.length() > maxLength)
    {
        toolTip = toolTip.left(maxLength - 3) + QStringLiteral("...");
    }
    if (m_systemTray->toolTip() != toolTip)
    {
        m_systemTray->setToolTip(toolTip);
    }
}

// Widget slot: ShowToastMessage
void MainDlg::OnShowToastMessage()
{
    if (m_isHidden &&
        m_systemTray && QSystemTrayIcon::supportsMessages() && VariantValue::Key("TrayTrackInfo").TryGet<bool>(m_config).value_or(false))
    {
        const lock_guard<recursive_mutex> guard(m_mtxTitleInfo);

        // show toast, if ...
        //    - there is information to show
        //    - no new information is pending
        if ((!m_strCurrentArtistInTray.isEmpty() || !m_strCurrentTrackInTray.isEmpty()) && m_timePointShowToastMessage.load() == 0)
        {
            QIcon ico;

            if (!m_currentArt.isNull())
            {
                ico.addPixmap(QPixmap::fromImage(m_currentArt));
            }
            else
            {
                ico = m_iconApp;
            }
            if (m_bUseWinToast)
            {
                // Note: the handler is owned by WinToast and may outlive this dialog,
                // its callbacks are invoked on a WinRT thread.
                class WinToastHandler
                    : public IWinToastHandler
                {
                private:
                    wstring m_pathImageFile;
                    const shared_ptr<ToastActivationTarget> m_target;

                public:
                    WinToastHandler(const vector<unsigned char>& imagePng, uint64_t imagePostFix,
                        shared_ptr<ToastActivationTarget> target)
                        : m_target{ std::move(target) }
                    {
                        if (!imagePng.empty())
                        {
                            // Unicode aware: the temp path contains the user name
                            wchar_t buf[MAX_PATH + 1]{};
                            const DWORD count = ::GetTempPathW(MAX_PATH + 1, buf);

                            if (count > 0 && count <= MAX_PATH)
                            {
                                try
                                {
                                    m_pathImageFile.assign(buf, count);
                                    m_pathImageFile += L"SonoraPlay_TempAlbumArt_" + to_wstring(imagePostFix) + L".png";

                                    QFile file(QString::fromStdWString(m_pathImageFile));
                                    const auto size = static_cast<qint64>(imagePng.size());

                                    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate) ||
                                        file.write(reinterpret_cast<const char*>(imagePng.data()), size) != size)
                                    {
                                        throw runtime_error("can not save image to file");
                                    }
                                }
                                catch(...)
                                {
                                    if (!m_pathImageFile.empty())
                                    {
                                        ::DeleteFileW(m_pathImageFile.c_str());
                                    }
                                    m_pathImageFile.clear();
                                }
                            }
                        }
                    }

                    ~WinToastHandler()
                    {
                        // (no logging: we might get destroyed after the logger during process exit)
                        if (!m_pathImageFile.empty())
                        {
                            ::DeleteFileW(m_pathImageFile.c_str());
                        }
                    }

                    bool HasImage() const noexcept
                    {
                        return !m_pathImageFile.empty();
                    }

                    const wstring& GetImagePath() const noexcept
                    {
                        return m_pathImageFile;
                    }

                protected:
                    // WinToast Events implementation
                    void toastActivated() const override
                    {
                        // a click on the toast brings up the main window
                        Activate();
                    }

                    void toastActivated(int) const override
                    {
                        Activate();
                    }

                    void toastActivated(std::wstring) const override
                    {
                        Activate();
                    }

                    void toastDismissed(WinToastDismissalReason) const override
                    {
                    }

                    void toastFailed() const override
                    {
                    }

                private:
                    void Activate() const noexcept
                    {
                        if (m_target)
                        {
                            m_target->Activate();
                        }
                    }
                };

                auto handler = make_unique<WinToastHandler>(!m_currentArt.isNull() ? m_currentArtPng : vector<unsigned char>{},
                    ++m_fileImagePostFix, m_toastActivationTarget);

                WinToastTemplate toastMessage = WinToastTemplate(handler->HasImage() ?
                    WinToastTemplate::ImageAndText02 : WinToastTemplate::Text02);

                if (handler->HasImage())
                {
                    toastMessage.setImagePath(handler->GetImagePath());
                }
                toastMessage.setTextField(m_strCurrentArtistInTray.toStdWString(), WinToastTemplate::FirstLine);
                toastMessage.setTextField(m_strCurrentTrackInTray.toStdWString(), WinToastTemplate::SecondLine);
                toastMessage.setAudioOption(WinToastTemplate::AudioOption::Silent);

                // if you don't see any toast messages ... notifications are probably disabled on your system!
                if (WinToast::instance()->showToast(toastMessage, handler.release()) < 0)
                {
                    spdlog::error("WinToast::showToast failed");
                    m_trayMessageUrl.clear();
                    m_systemTray->showMessage(m_strCurrentArtistInTray, m_strCurrentTrackInTray, ico);
                }
            }
            else
            {
                m_trayMessageUrl.clear();
                m_systemTray->showMessage(m_strCurrentArtistInTray, m_strCurrentTrackInTray, ico);
            }
        }
    }
    m_multimediaStateReceiver->OnUpdateTrackInfo();
}

// Widget slot: ShowAdArt
void MainDlg::OnShowAdArt()
{
    {
        const lock_guard<recursive_mutex> guard(m_mtxTitleInfo);

        m_currentArt = QImage{};
        UpdateAlbumArtCache();
    }
    UpdateNowPlaying();
    m_multimediaStateReceiver->OnUpdateTrackInfo();
}

// GUI thread, m_mtxTitleInfo must be held:
// encode the album art for GetTrackInfo, which is called on other threads
void MainDlg::UpdateAlbumArtCache()
{
    if (!m_currentArt.isNull())
    {
        // (thumbnails: toasts, the Windows media overlay)
        constexpr int maxSize = 300;
        const QImage art = m_currentArt.width() > maxSize || m_currentArt.height() > maxSize ?
            m_currentArt.scaled(maxSize, maxSize, Qt::KeepAspectRatio, Qt::SmoothTransformation) : m_currentArt;

        m_currentArtPng = EncodePng(art);
    }
    else
    {
        m_currentArtPng.clear();
    }
}

// Widget slot: show album art
void MainDlg::OnAlbumArt()
{
    ImageQueueItemPtr item;
    {
        const lock_guard<mutex> guard(m_mtx);

        if (!m_imageQueue.empty())
        {
            do
            {
                item = std::move(m_imageQueue.front());
                m_imageQueue.pop_front();
            } while (!m_imageQueue.empty());
        }
        else
        {
            return;
        }
    }
    assert(item);

    try
    {
        const lock_guard<recursive_mutex> guard(m_mtxTitleInfo);

        if (item->second == "NONE"s)
        {
            m_currentArt = QImage{};
            UpdateAlbumArtCache();
        }
        else
        {
            QImage albumArt;

            if (albumArt.loadFromData(item->first, item->second.c_str()))
            {
                m_currentArt = albumArt.convertToFormat(QImage::Format_ARGB32_Premultiplied);
                UpdateAlbumArtCache();
            }
        }
        UpdateNowPlaying();
    }
    catch (const exception& e)
    {
        spdlog::error("failed to show the album art: {}", e.what());
    }
    m_multimediaStateReceiver->OnUpdateTrackInfo();
}

// Widget slot: UpdateWidgets
void MainDlg::OnUpdateWidgets()
{
    if (!m_view)
    {
        return;
    }
    if (VariantValue::Key("ShowToolTips").TryGet<bool>(m_config).value_or(false))
    {
        m_view->PreviousButton()->setToolTip(GetString(StringID::TOOLTIP_PREV_TRACK));
        m_view->NextButton()->setToolTip(GetString(StringID::TOOLTIP_NEXT_TRACK));
        m_view->PlayPauseButton()->setToolTip(GetString(StringID::TOOLTIP_PLAY_PAUSE));
    }
    else
    {
        const QString emtpy;
        m_view->PreviousButton()->setToolTip(emtpy);
        m_view->NextButton()->setToolTip(emtpy);
        m_view->PlayPauseButton()->setToolTip(emtpy);
    }
    UpdateMultimediaControlAccessibleNames();

    // the AirPlay name: in the status and in the hint how to connect
    const QString name = QString::fromStdString(VariantValue::Key("APname").Get<string>(m_config));
    m_view->SetIdleTexts(GetString(StringID::NOW_PLAYING_WAITING), GetString(StringID::NOW_PLAYING_HINT).arg(name));
    UpdateStatus();
    UpdateNowPlaying();
}

// Widget slot: ShowStatus ("ready": the RAOP service has been created)
void MainDlg::OnShowStatus(QString status)
{
    if (ShownClient().isEmpty() && m_view)
    {
        m_view->SetStatus(ui::TurntableView::Status::Ready, status + QStringLiteral(" \u00B7 ") +
            QString::fromStdString(VariantValue::Key("APname").Get<string>(m_config)));
    }
}

// Widget slot: SetProgressInfo
void MainDlg::OnProgressInfo(int currentSeconds, int totalSeconds, QString connectedClient)
{
    const bool clientChanged = m_connectedClient != connectedClient;

    if (clientChanged)
    {
        const QString previousClient = std::exchange(m_connectedClient, connectedClient);
        UpdateTrayToolTip();

        if (connectedClient.isEmpty())
        {
            m_sessionActive = false;

            // The session has ended. Senders end it on a pause, too (AirPlay 1 ones do): as long as it can be
            // resumed from here, its track stays, and the buttons resume it (window, mini player, media overlay).
            if (m_remoteControlAvailable && !m_dialogClosed && m_playedInSession)
            {
                spdlog::debug("{} has ended its session, it can be resumed from here", previousClient.toStdString());
                m_heldClient = previousClient;

                // (not forever: a sender which has left the network may stay listed by mDNS for a long time)
                if (m_heldTimer)
                {
                    m_heldTimer->start();
                }
                UpdateStatus();
                UpdateNowPlaying();
                UpdateVolumeLevel();
                UpdateMiniPlayer();
            }
            else
            {
                ClearSession();
            }
            return;
        }
        // a new sender (not the paused one, which is back): the mini player may show up by itself again
        if (connectedClient != m_heldClient)
        {
            m_miniPlayerDismissed = false;

            // (it may be playing already: a sender which takes over while another one plays, or one whose name
            // has just been resolved, comes without a new play state)
            m_playedInSession = m_isPlaying;
        }
        m_heldClient.clear();

        // (its name is taken out of the log of a bug report)
        if (!m_seenSenders.contains(connectedClient))
        {
            m_seenSenders.append(connectedClient);

            if (m_seenSenders.size() > 16)
            {
                m_seenSenders.removeFirst();
            }
        }
        // a sender is here: the network works (no notice about it)
        UpdateNotice();

        // its track info goes to the media overlay
        m_multimediaStateReceiver->OnUpdateSessionState(true);
    }
    else if (connectedClient.isEmpty() && !m_heldClient.isEmpty())
    {
        // (paused: the last progress stays)
        return;
    }
    m_labelTotalTimeTitleInfo->SetValue(currentSeconds, totalSeconds);

    QString elapsed;

    if (totalSeconds > 0 && currentSeconds >= 0 && currentSeconds <= totalSeconds)
    {
        elapsed = TimeLabel::FormatTimeInfo(currentSeconds);
    }
    else
    {
        elapsed = currentSeconds > 0 ? TimeLabel::FormatTimeInfo(currentSeconds) : TimeLabel::undefinedTimeLabel;
    }
    m_view->SetProgress(currentSeconds, totalSeconds, elapsed);

    // (empty only without any sender since the start: the end of a session has returned above)
    const bool session = !m_connectedClient.isEmpty();
    m_sessionActive = session;
    m_view->SetSession(session);

    if (m_miniPlayer)
    {
        m_miniPlayer->SetSession(session);
        m_miniPlayer->SetProgress(session && totalSeconds > 0 ?
            std::optional<qreal>(std::clamp(static_cast<qreal>(currentSeconds) / totalSeconds, 0., 1.)) : std::nullopt);
    }
    UpdateStatus();

    if (clientChanged)
    {
        UpdateNowPlaying();
        UpdateVolumeLevel();
        UpdateMiniPlayer();
    }
}

// the user's playback settings, as shown with the connection details
QString MainDlg::GetPlaybackInfo() const
{
    const auto preset = AppSettings::GetLatencyPreset(m_config);
    QString info = GetString(StringID::CONNECTION_LATENCY).arg(GetString(AppSettings::GetLatencyPresetNameId(preset)));

    if (AppSettings::IsExclusiveOutput(m_config))
    {
        info += QStringLiteral(", ") + GetString(StringID::CONNECTION_EXCLUSIVE);
    }
    return info;
}

// Widget slot: SetConnectionInfo
void MainDlg::OnConnectionInfo(QString info)
{
    const bool show = VariantValue::Key("ShowConnectionInfo").TryGet<bool>(m_config).value_or(true);

    if (m_connectionInfo != info)
    {
        m_connectionInfo = info;

        // the log: when it changes, not every second for the sync offset ("... | PTP timing (in sync: +0.25 ms)")
        QString logged = info;

        if (const qsizetype at = logged.indexOf(QStringLiteral(" (in sync")); at >= 0)
        {
            logged.truncate(at);
        }
        if (logged != m_loggedConnectionInfo)
        {
            m_loggedConnectionInfo = logged;

            if (!info.isEmpty())
            {
                spdlog::info("Connection: {}", info.toStdString());
            }
        }
        UpdateTrayToolTip();
    }
    // a short caption ("AirPlay 2 · ALAC 48 kHz · 24-bit"), the details as its tooltip:
    // protocol, codec, format, encryption + latency preset, output mode
    const QString details = info.isEmpty() ? QString{} : info + QStringLiteral(" | ") + GetPlaybackInfo();

    // "AirPlay 2 · one app" at the top, "ALAC 48 kHz · 24-bit" below the track
    QString protocol = ConnectionInfo::Protocol(info);
    QString scopeTip;

    if (!protocol.isEmpty())
    {
        shared_ptr<RaopServer> raopServer;
        {
            const lock_guard<mutex> guard(m_mtx);
            raopServer = m_raopServer;
        }
        const QString sender = raopServer ? QString::fromStdString(raopServer->GetSenderDetails()) : QString{};

        switch (ConnectionInfo::SoundScope(info, sender))
        {
        case ConnectionInfo::Scope::AllSound:
            protocol += QStringLiteral(" \u00B7 ") + GetString(StringID::SCOPE_ALL_SOUND);
            scopeTip = GetString(StringID::TOOLTIP_SCOPE_ALL_SOUND);
            break;

        case ConnectionInfo::Scope::OneApp:
            protocol += QStringLiteral(" \u00B7 ") + GetString(StringID::SCOPE_ONE_APP);
            scopeTip = GetString(StringID::TOOLTIP_SCOPE_ONE_APP);
            break;

        default:
            break;
        }
    }
    m_view->SetProtocol(protocol, scopeTip);
    m_view->SetCaption(show ? ConnectionInfo::Format(info) : QString{}, details);
}

// GUI thread: this device has refused the exclusive mode. It isn't asked again (each attempt stops the sound of the
// other apps on it), until the exclusive mode is turned off and on in the settings.
void MainDlg::OnExclusiveRefused(QString deviceId, QString deviceName)
{
    if (m_shutdownDone || deviceId.isEmpty())
    {
        return;
    }
    auto refused = AppSettings::GetExclusiveRefused(m_config);

    if (refused.emplace(deviceId.toStdString(), deviceName.toStdString()).second)
    {
        AppSettings::SetExclusiveRefused(m_config, refused);
        PersistSettings();
    }
    ShowInfoNotice(GetString(StringID::NOTICE_EXCLUSIVE_REFUSED).arg(deviceName.isEmpty() ? deviceId : deviceName));
}

// Widget slot: "This process should end"
void MainDlg::OnQuit()
{
    // a real quit: the close events don't just hide the window
    m_quitRequested = true;

    if (m_systemTray)
    {
        m_systemTray->hide();
    }
    m_app->setQuitOnLastWindowClosed(true);
    close();
    m_app->quit();
}

// Widget override: the dialog is closing -> hide it in the tray, or end/shutdown
void MainDlg::closeEvent(QCloseEvent* event)
{
    // The close button, Alt+F4 and "Close window" of the taskbar hide the window, while the tray icon can
    // bring it back. Quitting (menu, tray) and the end of the Windows session close it for real.
    if (!m_quitRequested && !m_shutdownDone && !m_sessionEnding && !m_dialogClosed && CanHideToTray())
    {
        event->ignore();
        spdlog::info("closing the window: hidden in the tray");

        StoreWindowGeometry(false);
        hide();
        PersistSettings();
        ShowCloseToTrayHint();
        return;
    }
    {
        // apply a wait cursor, because shutting down the services may take a few seconds (in edge cases)
        QApplication::setOverrideCursor(Qt::WaitCursor);
        const ScopeContext restoreOverrideCursor([]() {
            QApplication::restoreOverrideCursor();
            });

        Shutdown();
    }
    QWidget::closeEvent(event);
}

// once: tells that Sonora Play goes on in the tray when its window is closed
void MainDlg::ShowCloseToTrayHint()
{
    if (VariantValue::Key("CloseToTrayHintShown").TryGet<bool>(m_config).value_or(false))
    {
        return;
    }
    VariantValue::Key("CloseToTrayHintShown").Set(m_config, true);
    PersistSettings();

    const QString title = ToQString(AppInfo::Name);
    const QString text = GetString(StringID::HINT_CLOSE_TO_TRAY);

    if (m_bUseWinToast)
    {
        // Note: the handler is owned by WinToast and may outlive this dialog,
        // its callbacks are invoked on a WinRT thread.
        class HintToastHandler
            : public IWinToastHandler
        {
        public:
            explicit HintToastHandler(shared_ptr<ToastActivationTarget> target)
                : m_target{ std::move(target) }
            {
            }

        protected:
            // a click on the hint brings up the window again
            void toastActivated() const override
            {
                Activate();
            }

            void toastActivated(int) const override
            {
                Activate();
            }

            void toastActivated(std::wstring) const override
            {
                Activate();
            }

            void toastDismissed(WinToastDismissalReason) const override
            {
            }

            void toastFailed() const override
            {
            }

        private:
            void Activate() const noexcept
            {
                if (m_target)
                {
                    m_target->Activate();
                }
            }

            const shared_ptr<ToastActivationTarget> m_target;
        };

        WinToastTemplate toastMessage(WinToastTemplate::Text02);

        toastMessage.setTextField(title.toStdWString(), WinToastTemplate::FirstLine);
        toastMessage.setTextField(text.toStdWString(), WinToastTemplate::SecondLine);
        toastMessage.setAudioOption(WinToastTemplate::AudioOption::Silent);

        // (WinToast owns the handler, also if it fails)
        if (WinToast::instance()->showToast(toastMessage, new HintToastHandler(m_toastActivationTarget)) >= 0)
        {
            return;
        }
        spdlog::error("WinToast::showToast failed");
    }
    if (m_systemTray && m_systemTray->isVisible() && QSystemTrayIcon::supportsMessages())
    {
        m_trayMessageUrl.clear();
        m_systemTray->showMessage(title, text, m_iconApp);
    }
}

// Widget override: native (Windows) messages
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
bool MainDlg::nativeEvent(const QByteArray& eventType, void* message, qintptr* result)
#else
bool MainDlg::nativeEvent(const QByteArray& eventType, void* message, long* result)
#endif
{
    if (message && eventType == "windows_generic_MSG")
    {
        const MSG* msg = static_cast<const MSG*>(message);

        if (msg->message == WM_QUERYENDSESSION || (msg->message == WM_ENDSESSION && msg->wParam))
        {
            // Windows ends the session (logoff, shutdown, restart, update):
            // the process may be terminated without any further notice
            spdlog::info("session end: saving the settings");

            // (closing the window ends the app now, it isn't hidden in the tray)
            m_sessionEnding = true;
            PersistSettings();
        }
        else if (msg->message == WM_ENDSESSION && !msg->wParam)
        {
            // the session goes on after all
            m_sessionEnding = false;
        }
    }
    // let Qt handle the message as well
    return QWidget::nativeEvent(eventType, message, result);
}

// Widget override: Window shows up
void MainDlg::showEvent(QShowEvent* event)
{
    m_isHidden = false;
    spdlog::debug("showEvent");

    // (the network may have changed meanwhile)
    if (!m_firstShowEvent)
    {
        StartNetworkCheck();
    }

    // the main window is back: the mini player goes (unless it's shown always)
    m_miniPlayerManual = false;
    m_miniPlayerDismissed = false;
    UpdateMiniPlayer();

    if (m_volumeTimer)
    {
        UpdateVolumeLevel();
        m_volumeTimer->start();
    }

    const bool firstShowEvent = m_firstShowEvent;

    if (firstShowEvent)
    {
        // initialize System Integrated Multimedia Control
        InitializeSystemIntegration();

        // (with a tray icon, Start() doesn't even show the window)
        if (VariantValue::Key("StartMinimized").TryGet<bool>(m_config).value_or(false))
        {
            spdlog::info("start minimized");
            Minimize();
        }
    }
    else
    {
        if (m_ackShowEvent.load() == 0)
        {
            // this is an Event *not* issued by us
            // so we need to re-issue it correctly
            m_asyncTasks.emplace_back([this]{
                this_thread::sleep_for(10ms);
                spdlog::debug("re-issue ShowWindow Event");
                ActivateWindow();
            });
            return;
        }
    }
    emit UpdateWidgets();
    QWidget::showEvent(event);
}

// GUI thread: once, before the window is shown for the first time (or instead of it)
void MainDlg::InitializeSystemIntegration()
{
    if (!m_firstShowEvent.exchange(false))
    {
        return;
    }
    // (winId() creates the native window, also if it's never shown)
    m_multimediaStateReceiver->Initialize(this, this, reinterpret_cast<NativeWindowHandle>(this->winId()));
}

// the window can be hidden: the tray icon brings it back
bool MainDlg::CanHideToTray() const
{
    return QSystemTrayIcon::isSystemTrayAvailable() && m_systemTray &&
        VariantValue::Key("TrayIcon").TryGet<bool>(m_config).value_or(true);
}

// GUI thread, called once by main()
void MainDlg::Start()
{
    // the output devices and the settings window are prepared while nothing else happens: they open at once then
    ListAudioDevices();

    // a crash last time: it's offered to be reported
    m_lastCrash = CrashHandler::TakeLastCrash();

    if (!m_lastCrash.isEmpty())
    {
        spdlog::warn("Sonora Play crashed last time: {}", m_lastCrash.toStdString());
    }
    UpdateNotice();

    // the network, a little later (the start isn't slowed down)
    QTimer::singleShot(2500, this, [this]() { StartNetworkCheck(); });
    m_networkTimer->start();

    // an update has just been installed?
    QTimer::singleShot(3000, this, [this]() { CheckFinishedUpdate(); });
    QTimer::singleShot(1500, this, [this]() { SettingsWindow(); });

    const bool startMinimized = VariantValue::Key("StartMinimized").TryGet<bool>(m_config).value_or(false);

    if ((m_startInBackground || startMinimized) && CanHideToTray())
    {
        // tray only: the window isn't shown at all
        spdlog::info("starting in the background");
        InitializeSystemIntegration();

        m_isHidden = true;
        emit UpdateWidgets();
        return;
    }
    if (m_startInBackground)
    {
        // no tray icon: the taskbar has to bring the window back
        showMinimized();
        return;
    }
    show();
}

void MainDlg::Minimize()
{
    setWindowState(Qt::WindowMinimized);

    // only hide Window, if we do have a tray icon
    // otherwise we won't be able to restore the Window again
    if (QSystemTrayIcon::isSystemTrayAvailable() && VariantValue::Key("TrayIcon").TryGet<bool>(m_config).value_or(true))
    {
        auto asyncHideWindow = async(launch::async, [this]() -> void
        {
            this_thread::sleep_for(100ms);
            HideWindow();
        });
        const lock_guard<mutex> guard(m_mtx);
        m_listAsyncOperations.emplace_back(std::move(asyncHideWindow));
    }
}

// Widget override: Window is collapsing
void MainDlg::hideEvent(QHideEvent* event)
{
    m_isHidden = true;

    if (m_volumeTimer)
    {
        m_volumeTimer->stop();
    }
    spdlog::debug("hideEvent");
    QWidget::hideEvent(event);
    UpdateMiniPlayer();
}

// Widget override: minimized, restored
void MainDlg::changeEvent(QEvent* event)
{
    QWidget::changeEvent(event);

    if (event->type() == QEvent::WindowStateChange)
    {
        if (m_view)
        {
            // (no turning record in a minimized window)
            m_view->RefreshAnimation();
        }
        if (!isMinimized() && isVisible())
        {
            m_miniPlayerManual = false;
            m_miniPlayerDismissed = false;
        }
        UpdateMiniPlayer();
    }
}

// Widget slot: HideWindow
void MainDlg::OnHideWindow()
{
    // show the main dialog
    hide();
}

// Widget slot: ActivateWindow
void MainDlg::OnActivateWindow()
{
    PrepareShowWindow();

    // show the main dialog
    setWindowState(Qt::WindowNoState);
    show();
    raise();
    activateWindow();
}

void MainDlg::PrepareShowWindow()
{
    ++m_ackShowEvent;

    m_asyncTasks.emplace_back([this]{
        this_thread::sleep_for(1s);
        --m_ackShowEvent;
        assert(m_ackShowEvent.load() >= 0);
    });
}

void MainDlg::OnRequest(RtpEndpoint*, std::unique_ptr<RtpPacket>&& packet)
{
    try
    {
        if (packet && packet->size())
        {
            const auto command = string((const char*)packet->data(), packet->size());

            spdlog::info("instance command request: {}", command);

            if (command == "show"s)
            {
                // (also when it's shown, but behind other windows or minimized)
                ActivateWindow();
            }
        }
    }
    catch(...)
    { 
    }
}

// Keyboard-Hook implementation
// Called on the keyboard hook thread for each key-down: it must return immediately
// (no locks held for long, no I/O), the commands are sent asynchronously.
// Returns true to consume the key.
bool MainDlg::OnKeyPressed(KeyboardHook::Key key) noexcept
{
    try
    {
        if (m_dialogClosed || !m_mediaControlEnabled || !m_remoteControlAvailable)
        {
            // no sender to control -> pass the key on to Windows
            return false;
        }
        const char* command = nullptr;
        bool consume = false;

        switch (key)
        {
        case KeyboardHook::Key::PlayPause:
        case KeyboardHook::Key::MediaNextTrack:
        case KeyboardHook::Key::MediaPreviousTrack:
        {
            if (IsSystemMediaControlActive())
            {
                // Windows routes the media keys to our SMTC session, which forwards them to
                // the sender. Handling them here as well would e.g. toggle play/pause twice.
                return false;
            }
            command = key == KeyboardHook::Key::PlayPause ? "playpause" :
                key == KeyboardHook::Key::MediaNextTrack ? "nextitem" : "previtem";
        }
        break;

        case KeyboardHook::Key::PauseBreak:
        {
            // not a media key, so SMTC doesn't see it
            command = "playpause";
        }
        break;

        case KeyboardHook::Key::VolumeDown:
        {
            // The volume keys control the sender's volume. Consume them,
            // otherwise Windows lowers its master volume as well (GitHub issue #47).
            command = "volumedown";
            consume = true;
        }
        break;

        case KeyboardHook::Key::VolumeUp:
        {
            command = "volumeup";
            consume = true;
        }
        break;

        default:
            return false;
        }

        SendDacpCommand(command, "a key");
        return consume;
    }
    catch (...)
    {
    }
    return false;
}

// (IMultimediaStateProvider: the buttons of the Windows media controls, which also get the media keys and the
// commands of other apps, e.g. of a headphone tool which pauses when an earbud is taken out)
void MainDlg::PlayPause() noexcept 
{
    try
    {
        SendDacpCommand("playpause"s, "the Windows media controls: a media key or another app");
    }
    catch(...)
    {
    }
}

void MainDlg::SkipNext() noexcept
{
    try
    {
        SendDacpCommand("nextitem"s, "the Windows media controls: a media key or another app");
    }
    catch(...)
    {
    }
}

void MainDlg::SkipPrevious() noexcept
{
    try
    {
        SendDacpCommand("previtem"s, "the Windows media controls: a media key or another app");
    }
    catch(...)
    {
    }
}

double MainDlg::GetVolume() const noexcept
{
    const double lfVolume = pow(10.0, VariantValue::Key("Volume").Get<int64_t>(m_config) * 0.00005);
    assert(lfVolume > 0. && lfVolume <= 1.);
    return lfVolume;
}

void MainDlg::SetVolume(double v) noexcept
{
    if (m_dialogClosed)
    {
        return;
    }
    try
    {
        m_threadSetVolume.emplace_back([this, targetVolume = v]() 
        {
            const ScopeContext determineCurrentVolume([this]() {
                m_currentVolume = VariantValue::Key("Volume").Get<int64_t>(m_config);
            });

            double currentVolume = pow(10.0, VariantValue::Key("Volume").Get<int64_t>(m_config) * 0.00005);

            if (targetVolume > currentVolume)
            {
                do
                {
                    if (m_dialogClosed)
                    {
                        return;
                    }
                    SendDacpCommandSync("volumeup"s);
                    
                    int tries = 0;
                    while (currentVolume == pow(10.0, VariantValue::Key("Volume").Get<int64_t>(m_config) * 0.00005))
                    {
                        // if the volume didn't change -> we wait here
                        this_thread::sleep_for(10ms);

                        if (tries++ > 20)
                        {
                            return;
                        }
                    }
                    currentVolume = pow(10.0, VariantValue::Key("Volume").Get<int64_t>(m_config) * 0.00005);
                } 
                while (targetVolume > currentVolume);
            }
            else if (targetVolume < currentVolume)
            {
                do
                {
                    if (m_dialogClosed)
                    {
                        return;
                    }
                    SendDacpCommandSync("volumedown"s);

                    int tries = 0;
                    while (currentVolume == pow(10.0, VariantValue::Key("Volume").Get<int64_t>(m_config) * 0.00005))
                    {
                        // if the volume didn't change -> we wait here
                        this_thread::sleep_for(10ms);

                        if (tries++ > 20)
                        {
                            return;
                        }
                    }
                    currentVolume = pow(10.0, VariantValue::Key("Volume").Get<int64_t>(m_config) * 0.00005);
                } 
                while (targetVolume < currentVolume);
            }
        });
    }
    catch (const exception& e)
    {
        spdlog::error("failed to set volume: {}", e.what());
    }
}

bool MainDlg::GetTrackInfo(wstring& track, wstring& album, wstring& artist, vector<unsigned char>& art) noexcept
{
    try
    {
        const lock_guard<recursive_mutex> guard(m_mtxTitleInfo);
        track = m_strCurrentTrackInTray.toStdWString();
        album = m_strCurrentAlbum.toStdWString();
        artist = m_strCurrentArtistInTray.toStdWString();

        if (track.empty() && !m_strCurrentTrack.isEmpty())
        {
            track = m_strCurrentTrack.toStdWString();
        }
        if (artist.empty() && !m_strCurrentArtist.isEmpty())
        {
            artist = m_strCurrentArtist.toStdWString();
        }
        // QPixmap must not be used off the GUI thread: the PNG has been encoded there already
        art = m_currentArtPng.empty() ? m_logoPng : m_currentArtPng;
        return true;
    }
    catch(...)
    {
    }
    return false;
}

// IMultimediaStateProvider implementation
void MainDlg::ShowWindow() noexcept
{
    try
    {
        ActivateWindow();
    }
    catch(...)
    {
    }
}

void MainDlg::QuitApp() noexcept
{
    try
    {
        // (set right away: the close events of the quit must not hide the window)
        m_quitRequested = true;
        Quit();
    }
    catch(...)
    {
    }
}

// Widget slot: About (a page of the settings)
void MainDlg::OnAbout()
{
    ShowSettings(SettingsDlg::Page::About);
}

// Widget slot: the settings
void MainDlg::OnOptions()
{
    // (where it was left the last time)
    ShowSettings(m_settingsDlg ? m_settingsDlg->CurrentPage() : SettingsDlg::Page::Receiver);
}

// Widget slot: the sound and the equalizer (a page of the settings)
void MainDlg::OnSound()
{
    ShowSettings(SettingsDlg::Page::Sound);
}

// the settings window: created once (in advance, when nothing else happens) and kept, so that it opens at once
SettingsDlg* MainDlg::SettingsWindow()
{
    if (!m_settingsDlg && !m_dialogClosed && !m_shutdownDone)
    {
        QElapsedTimer timer;
        timer.start();
        m_appliedSettings = CollectSettings();

        // (no parent: a window of its own, with a button in the taskbar, also while the main window is in the tray)
        auto* dlg = new SettingsDlg(m_appliedSettings, [this](int id) { return GetString(id); }, m_config, nullptr);
        dlg->setWindowIcon(m_iconApp);

        // every change is applied right away
        connect(dlg, &SettingsDlg::Changed, this, [this]()
            {
                if (!m_settingsDlg || m_dialogClosed)
                {
                    return;
                }
                const SettingsValues values = m_settingsDlg->Values();
                const SettingsValues applied = std::exchange(m_appliedSettings, values);
                ApplySettings(applied, values);
            });
        connect(dlg, &SettingsDlg::CheckUpdatesRequested, this, &MainDlg::OnCheckForUpdates);
        dlg->SetUpdateVersion(m_readyPath.isEmpty() ? QString{} : m_updateVersion);
        connect(dlg, &SettingsDlg::OpenLogFolderRequested, this, &MainDlg::OnOpenLogFolder);
        connect(dlg, &SettingsDlg::ReportProblemRequested, this, &MainDlg::OnReportProblem);
        connect(dlg, &SettingsDlg::InstallUpdateRequested, this, [this]() { StartUpdate(m_updateVersion); });

        // polished, laid out and its native window created now: showing it is quick then
        dlg->ensurePolished();

        if (dlg->layout())
        {
            dlg->layout()->activate();
        }
        (void)dlg->winId();
        m_settingsDlg = dlg;
        spdlog::debug("settings window created in {} ms", timer.elapsed());
    }
    return m_settingsDlg;
}

// the settings window on the given page
void MainDlg::ShowSettings(SettingsDlg::Page page)
{
    if (m_dialogClosed || m_shutdownDone)
    {
        return;
    }
    const bool existed = static_cast<bool>(m_settingsDlg);
    SettingsDlg* dlg = SettingsWindow();

    if (!dlg)
    {
        return;
    }
    if (existed && !dlg->isVisible())
    {
        // (changed meanwhile: the tray menu, the corner of the mini player, ...)
        m_appliedSettings = CollectSettings();
        dlg->Reload(m_appliedSettings);
    }
    // (the devices may have changed: listed in the background)
    ListAudioDevices();
    dlg->ShowPage(page);

    if (dlg->isMinimized())
    {
        dlg->setWindowState(dlg->windowState() & ~Qt::WindowMinimized);
    }
    dlg->show();
    dlg->raise();
    dlg->activateWindow();
}

// the choices of the output device: the Windows default, the devices listed last time, the one of the settings
vector<pair<QString, QString>> MainDlg::DeviceChoices(const QString& configured) const
{
    vector<pair<QString, QString>> devices;
    devices.emplace_back(QStringLiteral("default"), GetString(StringID::LABEL_DEFAULT_DEVICE));
    devices.insert(devices.end(), m_audioDevices.cbegin(), m_audioDevices.cend());

    if (std::none_of(devices.cbegin(), devices.cend(), [&configured](const auto& device) { return device.first == configured; }))
    {
        // the device of the settings isn't there right now (unplugged?): keep it, unless the user picks another one
        devices.emplace_back(configured, configured);
    }
    return devices;
}

// lists the output devices on a worker (it takes a while): the settings window gets them when they are there
void MainDlg::ListAudioDevices()
{
    if (m_dialogClosed || m_listingDevices.exchange(true))
    {
        return;
    }
    try
    {
        m_asyncTasks.emplace_back([this]()
            {
                vector<pair<QString, QString>> devices;

                try
                {
                    for (const auto& device : Audio::ListDevices())
                    {
                        if (device.first != "default"s)
                        {
                            devices.emplace_back(QString::fromStdString(device.first), QString::fromStdString(device.second));
                        }
                    }
                }
                catch (const exception& e)
                {
                    spdlog::error("failed to list the audio devices: {}", e.what());
                }
                QMetaObject::invokeMethod(this, [this, devices = std::move(devices)]()
                    {
                        m_listingDevices = false;
                        m_audioDevices = devices;

                        if (m_settingsDlg)
                        {
                            const QString configured = QString::fromStdString(VariantValue::Key("AudioDevice").TryGet<string>(m_config).value_or("default"s));
                            const auto choices = DeviceChoices(configured);
                            m_appliedSettings.devices = choices;
                            m_settingsDlg->SetDevices(choices, configured);
                        }
                    }, Qt::QueuedConnection);
            });
    }
    catch (const exception& e)
    {
        m_listingDevices = false;
        spdlog::error("failed to list the audio devices: {}", e.what());
    }
}

// the current settings, as the settings window shows them
SettingsValues MainDlg::CollectSettings()
{
    const auto latencyValues = AppSettings::GetLatencyValues(m_config);
    const string audioDevice = VariantValue::Key("AudioDevice").TryGet<string>(m_config).value_or("default"s);

    SettingsValues values;

    // AirPlay
    values.apName = QString::fromStdString(VariantValue::Key("APname").Get<string>(m_config));
    values.password = QString::fromStdString(VariantValue::Key("Password").Get<string>(m_config));
    values.hasPassword = VariantValue::Key("HasPassword").Get<bool>(m_config);
    values.airPlay2 = VariantValue::Key("EnableAirPlay2").TryGet<bool>(m_config).value_or(true);
    // AirPlay 2 requires FFmpeg for audio decoding
    values.airPlay2Supported = AirPlay2::Service::IsSupported();
    values.forceNativeDnsSD = VariantValue::Key("ForceNativeDnsSD").TryGet<bool>(m_config).value_or(false);

    // Now Playing
    values.showTrackInfo = !VariantValue::Key("NoMetaInfo").TryGet<bool>(m_config).value_or(false);
    values.showConnectionInfo = VariantValue::Key("ShowConnectionInfo").TryGet<bool>(m_config).value_or(true);
    values.theme = std::clamp(VariantValue::Key("Theme").TryGet<int>(m_config).value_or(0), 0, 2);
    values.spinRecord = VariantValue::Key("SpinRecord").TryGet<bool>(m_config).value_or(true);
    values.miniPlayer = IsMiniPlayerEnabled();
    values.miniPlayerCorner = std::clamp(VariantValue::Key("MiniPlayerCorner").TryGet<int>(m_config).value_or(3), 0, 3);
    values.miniPlayerMode = std::clamp(VariantValue::Key("MiniPlayerMode").TryGet<int>(m_config).value_or(0), 0, 2);

    // Sound: "default" follows the Windows default device (the devices are listed in the background)
    values.audioDevice = QString::fromStdString(audioDevice);
    values.devices = DeviceChoices(values.audioDevice);
    values.latencyPreset = AppSettings::GetLatencyPreset(m_config);
    values.startFillMs = latencyValues.startFillMs;
    values.customDeviceBufferMs = latencyValues.deviceBufferMs;
    values.exclusive = AppSettings::IsExclusiveOutput(m_config);
    {
        // where the exclusive mode doesn't work
        QStringList names;

        for (const auto& device : AppSettings::GetExclusiveRefused(m_config))
        {
            names << QString::fromStdString(device.second);
        }
        if (!names.isEmpty())
        {
            values.exclusiveNote = GetString(StringID::SUBTITLE_EXCLUSIVE_REFUSED).arg(names.join(QStringLiteral(", ")));
        }
    }

    // Control
    values.noMediaControl = VariantValue::Key("NoMediaControl").TryGet<bool>(m_config).value_or(false);
    values.sysMediaControl = VariantValue::Key("SystemIntegratedMultimediaControl").TryGet<bool>(m_config).value_or(true);

    // Window and startup
    values.trayAvailable = QSystemTrayIcon::isSystemTrayAvailable() && m_systemTray;
    values.trayIcon = VariantValue::Key("TrayIcon").TryGet<bool>(m_config).value_or(true);
    values.trayTrackInfo = VariantValue::Key("TrayTrackInfo").TryGet<bool>(m_config).value_or(false);
    values.startMinimized = VariantValue::Key("StartMinimized").Get<bool>(m_config);
    values.keepSticky = VariantValue::Key("KeepSticky").TryGet<bool>(m_config).value_or(false);
    values.autostart = AppSettings::IsAutostartEnabled(AppSettings::GetAutostartName(m_strConfigName));

    // General
    values.languages.emplace_back(GetString(StringID::LANGUAGE_AUTOMATIC), QString{});
    values.languageIndex = 0;
    const QString languageOverride = QString::fromStdString(AppSettings::GetLanguageOverride(m_config));

    for (const auto& entry : AppSettings::GetLanguages())
    {
        const QString code = QString::fromUtf8(entry.code);

        values.languages.emplace_back(QString::fromUtf8(entry.nativeName), code);

        // (compared by the language only: older versions stored e.g. "de-de")
        if (values.languageIndex == 0 && languageOverride.size() >= 2 &&
            code.left(2).compare(languageOverride.left(2), Qt::CaseInsensitive) == 0)
        {
            values.languageIndex = static_cast<int>(values.languages.size()) - 1;
        }
    }
    if (values.languageIndex == 0 && !languageOverride.isEmpty())
    {
        // a language of the settings we don't offer: keep it selectable
        values.languages.emplace_back(languageOverride, languageOverride);
        values.languageIndex = static_cast<int>(values.languages.size()) - 1;
    }
    values.checkForUpdates = VariantValue::Key("CheckForUpdates").TryGet<bool>(m_config).value_or(true);
    values.logToFile = VariantValue::Key("DebugLogFile").TryGet<bool>(m_config).value_or(false);

    return values;
}

// GUI thread: applies the changed settings
void MainDlg::ApplySettings(const SettingsValues& initial, const SettingsValues& values)
{
    using AppSettings::LatencyPreset;

    // all changes which need a restart of the RAOP service are collected: one restart only
    bool restartRaopService = false;
    bool languageChanged = false;

    //
    // window and startup
    //
    if (values.trayIcon != initial.trayIcon)
    {
        VariantValue::Key("TrayIcon").Set(m_config, values.trayIcon);
        ConfigureSystemTray();
    }
    if (values.keepSticky != initial.keepSticky)
    {
        VariantValue::Key("KeepSticky").Set(m_config, values.keepSticky);

        // (changing the flags hides the window)
        const bool visible = isVisible();
        setWindowFlag(Qt::WindowStaysOnTopHint, values.keepSticky);

        if (visible)
        {
            PrepareShowWindow();
            show();
        }
    }
    if (values.theme != initial.theme)
    {
        VariantValue::Key("Theme").Set(m_config, values.theme);
        ui::Theme::Instance().SetSchemePreference(static_cast<ui::SchemePreference>(std::clamp(values.theme, 0, 2)));
    }
    if (values.spinRecord != initial.spinRecord)
    {
        VariantValue::Key("SpinRecord").Set(m_config, values.spinRecord);
        m_view->SetSpinEnabled(values.spinRecord);
    }
    if (values.trayTrackInfo != initial.trayTrackInfo)
    {
        VariantValue::Key("TrayTrackInfo").Set(m_config, values.trayTrackInfo);

        if (m_trayTrackInfoAction)
        {
            m_trayTrackInfoAction->setChecked(values.trayTrackInfo);
        }
        UpdateTrayToolTip();
    }
    if (values.miniPlayer != initial.miniPlayer || values.miniPlayerMode != initial.miniPlayerMode ||
        values.miniPlayerCorner != initial.miniPlayerCorner)
    {
        VariantValue::Key("MiniPlayer").Set(m_config, values.miniPlayer);
        VariantValue::Key("MiniPlayerMode").Set(m_config, values.miniPlayerMode);
        VariantValue::Key("MiniPlayerCorner").Set(m_config, values.miniPlayerCorner);

        if (m_miniPlayer && values.miniPlayerCorner != initial.miniPlayerCorner)
        {
            m_miniPlayer->SetCorner(static_cast<ui::ScreenCorner>(values.miniPlayerCorner), this);
            m_miniPlayer->PlaceInCorner(m_miniPlayer->isVisible());
        }
        m_miniPlayerDismissed = false;
        UpdateMiniPlayer();
    }
    if (values.startMinimized != initial.startMinimized)
    {
        VariantValue::Key("StartMinimized").Set(m_config, values.startMinimized);
    }
    if (values.autostart != initial.autostart)
    {
        const wstring autostartName = AppSettings::GetAutostartName(m_strConfigName);
        bool autostartChanged = false;

        if (values.autostart)
        {
            // "<exe>" --background [-config=<name>]: just the tray icon after the logon
            const wstring autostartCommand = AppSettings::BuildAutostartCommand(m_strConfigName);

            if (autostartCommand.empty())
            {
                spdlog::error("could not get file path: {}", ::GetLastError());
            }
            else
            {
                autostartChanged = AppSettings::EnableAutostart(autostartName, autostartCommand);
            }
        }
        else
        {
            autostartChanged = AppSettings::DisableAutostart(autostartName);
        }

        if (!autostartChanged)
        {
            // never throw from a slot: just tell the user
            ShowMessageBox(m_config, StringID::AUTOSTART_FAILED, m_settingsDlg ? static_cast<QWidget*>(m_settingsDlg.data()) : this,
                MsgBoxType::Warning);
        }
    }

    //
    // AirPlay: name and password
    //
    if (values.apName != initial.apName || values.password != initial.password || values.hasPassword != initial.hasPassword)
    {
        VariantValue::Key("APname").Set(m_config, values.apName.toStdString());
        VariantValue::Key("Password").Set(m_config, values.password.toStdString());
        VariantValue::Key("HasPassword").Set(m_config, values.hasPassword);

        if (values.apName != initial.apName || values.hasPassword != initial.hasPassword ||
            (initial.hasPassword && values.password != initial.password))
        {
            restartRaopService = true;
        }
    }

    //
    // Now Playing: track info ("MetaInfo"), connection details
    //
    if (values.showTrackInfo != initial.showTrackInfo)
    {
        VariantValue::Key("NoMetaInfo").Set(m_config, !values.showTrackInfo);

        if (values.showTrackInfo)
        {
            shared_ptr<RaopServer> raopServer;
            {
                const lock_guard<mutex> guard(m_mtx);
                raopServer = m_raopServer;
            }
            if (raopServer && !raopServer->m_metaInfo)
            {
                restartRaopService = true;
            }
        }
        UpdateNowPlaying();
    }
    if (values.showConnectionInfo != initial.showConnectionInfo)
    {
        VariantValue::Key("ShowConnectionInfo").Set(m_config, values.showConnectionInfo);
        OnConnectionInfo(m_connectionInfo);
    }

    //
    // AirPlay: service discovery, AirPlay 2
    //
    if (values.forceNativeDnsSD != initial.forceNativeDnsSD)
    {
        VariantValue::Key("ForceNativeDnsSD").Set(m_config, values.forceNativeDnsSD);
        auto dnsSD = MakeShared<DnsSD>(initial.forceNativeDnsSD);

        if (dnsSD->SetForceNative(values.forceNativeDnsSD))
        {
            dnsSD.Clear();

            spdlog::info("Successfully changed DnsSD to {}", values.forceNativeDnsSD ? "native" : "bonjour");
            // restart the RAOP service
            restartRaopService = true;
        }
        else
        {
            spdlog::info("*Failed* to change DnsSD to {}", values.forceNativeDnsSD ? "native" : "bonjour");
        }
    }
    if (values.airPlay2 != initial.airPlay2)
    {
        VariantValue::Key("EnableAirPlay2").Set(m_config, values.airPlay2);

        // restart the RAOP service
        restartRaopService = true;
    }

    //
    // control
    //
    if (values.noMediaControl != initial.noMediaControl)
    {
        VariantValue::Key("NoMediaControl").Set(m_config, values.noMediaControl);
        m_mediaControlEnabled = !values.noMediaControl;
        UpdateMMState();

        // (serialized with the RAOP service (re-)starts)
        m_raopWorker.emplace_back([this]() -> void
            {
                try
                {
                    ConfigureDacpBrowser();
                }
                catch (const exception& e)
                {
                    spdlog::error("failed to configure the DACP browser: {}", e.what());
                }
            });
    }
    if (values.sysMediaControl != initial.sysMediaControl)
    {
        VariantValue::Key("SystemIntegratedMultimediaControl").Set(m_config, values.sysMediaControl);
        m_multimediaStateReceiver->Configure(values.sysMediaControl);

        if (values.sysMediaControl)
        {
            UpdateMMState();
            m_multimediaStateReceiver->OnUpdatePlayState(m_isPlaying);
            m_multimediaStateReceiver->OnUpdateTrackInfo();
        }
    }

    //
    // general
    //
    if (values.logToFile != initial.logToFile)
    {
        VariantValue::Key("DebugLogFile").Set(m_config, values.logToFile);
        EnableLogToFile(values.logToFile, LOG_FILE_NAME);
    }
    if (values.checkForUpdates != initial.checkForUpdates)
    {
        VariantValue::Key("CheckForUpdates").Set(m_config, values.checkForUpdates);

        if (m_updateChecker)
        {
            m_updateChecker->SetAutomatic(values.checkForUpdates);
        }
    }
    if (values.languageIndex != initial.languageIndex && values.languageIndex >= 0 &&
        values.languageIndex < static_cast<int>(values.languages.size()))
    {
        const string newLanguage = values.languages[static_cast<size_t>(values.languageIndex)].second.toStdString();

        if (newLanguage.empty())
        {
            // automatic: the Windows display language
            VariantValue::Key("Language").Remove(m_config);
        }
        else
        {
            VariantValue::Key("Language").Set(m_config, newLanguage);
        }
        languageChanged = true;
    }

    //
    // playback: used by the next session
    //
    bool playbackChanged = false;

    if (values.latencyPreset != initial.latencyPreset ||
        (values.latencyPreset == LatencyPreset::Custom && values.startFillMs != initial.startFillMs))
    {
        AppSettings::SetLatencyPreset(m_config, values.latencyPreset,
            values.latencyPreset == LatencyPreset::Custom ? optional<int>(values.startFillMs) : optional<int>{});
        playbackChanged = true;
    }
    if (values.exclusive != initial.exclusive)
    {
        AppSettings::SetExclusiveOutput(m_config, values.exclusive);

        // (turned on by hand: every device is tried again)
        AppSettings::SetExclusiveRefused(m_config, {});
        playbackChanged = true;
    }
    if (values.audioDevice != initial.audioDevice)
    {
        VariantValue::Key("AudioDevice").Set(m_config, values.audioDevice.toStdString());
        playbackChanged = true;
    }
    if (playbackChanged)
    {
        AppSettings::ApplyOutputOptions(m_config);

        // a running session keeps its buffers and device: restart it to use the new ones
        if (HasActiveSession())
        {
            restartRaopService = true;
        }
        // the latency preset and the output mode are part of the connection details
        OnConnectionInfo(m_connectionInfo);
    }
    UpdateWidgets();
    PersistSettings();

    if (restartRaopService)
    {
        RestartRaopService();
    }
    if (languageChanged)
    {
        // (the settings window tells that it takes effect after a restart)
        spdlog::info("language changed: takes effect after a restart");
    }
}

// "Report a problem": the user's text and the details below go to a new issue on GitHub (in the browser)
void MainDlg::OnReportProblem()
{
    ReportProblem({});
}

// "Report a problem" (crash: the description of a crash to report, empty: none)
void MainDlg::ReportProblem(const QString& crash)
{
    if (m_dialogClosed)
    {
        return;
    }
    // (fresh: the network may have changed since the last check)
    if (ShownClient().isEmpty())
    {
        wchar_t exe[MAX_PATH * 2]{};
        ::GetModuleFileNameW(nullptr, exe, MAX_PATH * 2);
        OnNetworkChecked(NetworkCheck::Check(exe));
    }
    BugReportDlg::Input input;
    input.systemDetails = SystemDetails();
    input.log = SanitizedLog();
    input.debugLog = VariantValue::Key("DebugLogFile").TryGet<bool>(m_config).value_or(false);
    input.crash = crash;

    const NetworkCheck::Problem problem = m_networkResult.MainProblem();

    if (problem != NetworkCheck::Problem::None)
    {
        input.networkProblem = NetworkProblemText(problem);
        input.canFixNetwork = NetworkCheck::Result::CanFix(problem) && !m_fixProcess;
    }
    {
        shared_ptr<RaopServer> raopServer;
        {
            const lock_guard<mutex> guard(m_mtx);
            raopServer = m_raopServer;
        }
        if (raopServer)
        {
            input.device = QString::fromStdString(raopServer->GetSenderDetails());
        }
    }
    QWidget* parent = m_settingsDlg && m_settingsDlg->isVisible() ? static_cast<QWidget*>(m_settingsDlg.data()) : this;
    BugReportDlg dlg([this](int id) { return GetString(id); }, std::move(input), parent);
    dlg.setWindowIcon(m_iconApp);
    connect(&dlg, &BugReportDlg::OpenLogFolderRequested, this, &MainDlg::OnOpenLogFolder);
    connect(&dlg, &BugReportDlg::OpenCrashFolderRequested, this, &MainDlg::OpenCrashFolder);
    connect(&dlg, &BugReportDlg::FixNetworkRequested, this, [this, &dlg]()
        {
            dlg.reject();
            FixNetwork();
        });
    connect(&dlg, &BugReportDlg::OpenSoundSettingsRequested, this, [this, &dlg]()
        {
            dlg.reject();
            ShowSettings(SettingsDlg::Page::Sound);
        });
    connect(&dlg, &BugReportDlg::OpenReceiverSettingsRequested, this, [this, &dlg]()
        {
            dlg.reject();
            ShowSettings(SettingsDlg::Page::Receiver);
        });
    dlg.exec();
}

// the recent log for a report: the addresses, IDs and names (the senders, this receiver, the user, the PC) taken out
QStringList MainDlg::SanitizedLog()
{
    QList<::Diagnostics::Secret> secrets = ::Diagnostics::SystemSecrets();
    const QString name = QString::fromStdString(VariantValue::Key("APname").TryGet<string>(m_config).value_or(""s));

    if (!name.isEmpty() && name != ToQString(AppInfo::Name))
    {
        secrets.append({ name, QStringLiteral("<receiver>") });
    }
    for (const QString& sender : m_seenSenders)
    {
        secrets.append({ sender, QStringLiteral("<sender>") });
    }
    // (the output devices are named in the log: "Audio: playing on 'Headphones (Anna's AirPods)'")
    for (const auto& device : m_audioDevices)
    {
        secrets.append({ device.second, QStringLiteral("<device>") });
    }
    // (all at once: the same address is the same <ipN> in every line)
    const QStringList lines = ::Diagnostics::RecentLogLines(80);

    if (lines.isEmpty())
    {
        return {};
    }
    return ::Diagnostics::Sanitize(lines.join(QLatin1Char('\n')), secrets).split(QLatin1Char('\n'));
}

// the folder of the crash reports in the Explorer
void MainDlg::OpenCrashFolder()
{
    const QString folder = CrashHandler::Folder();

    if (!folder.isEmpty())
    {
        QDesktopServices::openUrl(QUrl::fromLocalFile(folder));
    }
}

// GUI thread: the network is checked in the background (the firewall rules take a moment)
void MainDlg::StartNetworkCheck()
{
    if (m_dialogClosed || m_shutdownDone || !ShownClient().isEmpty())
    {
        return;
    }
    if (m_networkCheck.valid() && m_networkCheck.wait_for(0s) != future_status::ready)
    {
        return;
    }
    wchar_t exe[MAX_PATH * 2]{};
    ::GetModuleFileNameW(nullptr, exe, MAX_PATH * 2);

    m_networkCheck = async(launch::async, [this, path = wstring(exe)]()
        {
            const NetworkCheck::Result result = NetworkCheck::Check(path);
            QMetaObject::invokeMethod(this, [this, result]() { OnNetworkChecked(result); }, Qt::QueuedConnection);
        });
}

// GUI thread
void MainDlg::OnNetworkChecked(const NetworkCheck::Result& result)
{
    const NetworkCheck::Problem previous = m_networkResult.MainProblem();
    m_networkResult = result;
    const NetworkCheck::Problem problem = result.MainProblem();

    if (problem != previous)
    {
        spdlog::info("network check: {}", result.Summary().toStdString());

        // a dismissed problem comes back, if another one has been in between
        if (problem != m_dismissedProblem)
        {
            m_dismissedProblem = NetworkCheck::Problem::None;
        }
    }
    // in the tray (once per problem): the window isn't seen
    if (problem != NetworkCheck::Problem::None && problem != NetworkCheck::Problem::Vpn && problem != m_trayNotifiedProblem &&
        m_isHidden && ShownClient().isEmpty() && m_systemTray && QSystemTrayIcon::supportsMessages())
    {
        m_trayNotifiedProblem = problem;
        m_trayMessageUrl.clear();
        m_systemTray->showMessage(GetString(StringID::NOTICE_NOT_FOUND_TITLE), NetworkProblemText(problem), m_iconApp);
    }
    UpdateNotice();
}

QString MainDlg::NetworkProblemText(NetworkCheck::Problem problem) const
{
    switch (problem)
    {
    case NetworkCheck::Problem::NoNetwork:          return GetString(StringID::NOTICE_NO_NETWORK_TEXT);
    case NetworkCheck::Problem::FirewallBlocked:    return GetString(StringID::NOTICE_BLOCKED_TEXT);
    case NetworkCheck::Problem::PublicNetwork:      return GetString(StringID::NOTICE_PUBLIC_TEXT);
    case NetworkCheck::Problem::FirewallNoRule:     return GetString(StringID::NOTICE_NO_RULE_TEXT);
    case NetworkCheck::Problem::Vpn:                return GetString(StringID::NOTICE_VPN_TEXT).arg(m_networkResult.vpnName);
    default:                                        return {};
    }
}

// the fix: an elevated second instance (Windows asks), watched by m_fixTimer
void MainDlg::FixNetwork()
{
    if (m_fixProcess || m_dialogClosed)
    {
        return;
    }
    wchar_t exe[MAX_PATH * 2]{};
    ::GetModuleFileNameW(nullptr, exe, MAX_PATH * 2);
    // (the network becomes private only when the notice has said so)
    m_fixProcess = NetworkCheck::StartFix(exe, m_networkResult.MainProblem() == NetworkCheck::Problem::PublicNetwork);

    if (!m_fixProcess)
    {
        ShowInfoNotice(GetString(StringID::NOTICE_FIX_FAILED));
        return;
    }
    m_fixTimer->start();
    UpdateNotice();
}

void MainDlg::CheckNetworkFix()
{
    if (!m_fixProcess)
    {
        m_fixTimer->stop();
        return;
    }
    if (::WaitForSingleObject(static_cast<HANDLE>(m_fixProcess), 0) != WAIT_OBJECT_0)
    {
        return;
    }
    DWORD exitCode = 1;
    ::GetExitCodeProcess(static_cast<HANDLE>(m_fixProcess), &exitCode);
    Updater::CloseProcess(m_fixProcess);
    m_fixTimer->stop();
    spdlog::info("network check: the fix has ended with {}", exitCode);

    // what it has done: checked again right away
    m_dismissedProblem = NetworkCheck::Problem::None;
    ShowInfoNotice(GetString(exitCode == 0 ? StringID::NOTICE_FIXED : StringID::NOTICE_FIX_FAILED));
    StartNetworkCheck();
}

void MainDlg::ShowInfoNotice(const QString& text)
{
    m_infoNotice = text;
    m_infoNoticeTimer->start();
    UpdateNotice();
}

// GUI thread: the most important notice (a crash, a network problem without a sender, a fix's result), or none
void MainDlg::UpdateNotice()
{
    if (!m_notice || !m_noticeFrame)
    {
        return;
    }
    using Kind = ui::NoticeBar::Kind;
    const NetworkCheck::Problem problem = m_networkResult.MainProblem();
    bool show = true;

    if (!m_lastCrash.isEmpty())
    {
        m_notice->SetNotice(Kind::Error, GetString(StringID::NOTICE_CRASH_TITLE), GetString(StringID::NOTICE_CRASH_TEXT),
            GetString(StringID::BUTTON_REPORT));
    }
    else if (!m_infoNotice.isEmpty())
    {
        m_notice->SetNotice(Kind::Info, {}, m_infoNotice, {});
    }
    else if (problem != NetworkCheck::Problem::None && problem != m_dismissedProblem && ShownClient().isEmpty())
    {
        QString action;

        if (!m_fixProcess)
        {
            action = problem == NetworkCheck::Problem::PublicNetwork ? GetString(StringID::BUTTON_MAKE_PRIVATE) :
                NetworkCheck::Result::CanFix(problem) ? GetString(StringID::BUTTON_FIX) : QString{};
        }
        m_notice->SetNotice(problem == NetworkCheck::Problem::Vpn ? Kind::Info : Kind::Warning, GetString(StringID::NOTICE_NOT_FOUND_TITLE),
            NetworkProblemText(problem), action);
    }
    else
    {
        show = false;
    }
    if (m_noticeFrame->isVisible() != show)
    {
        m_noticeFrame->setVisible(show);
        setMinimumSize(minimumSizeHint());
    }
}

// The details of a bug report: versions and settings, nothing personal (no AirPlay name, no device names, no addresses).
// In English: they're read by the developers.
QString MainDlg::SystemDetails()
{
    const auto onOff = [](bool on) { return on ? QStringLiteral("on") : QStringLiteral("off"); };
    const auto flag = [this](const char* key, bool fallback) { return VariantValue::Key(key).TryGet<bool>(m_config).value_or(fallback); };

    wchar_t exe[MAX_PATH * 2]{};
    ::GetModuleFileNameW(nullptr, exe, MAX_PATH * 2);
    const bool installed = Updater::KindOf(exe) == Updater::Kind::Installer;

    QStringList lines;
    lines << QStringLiteral("Sonora Play %1 (%2, %3)").arg(ToQString(AppInfo::Version), installed ? QStringLiteral("installed") :
        QStringLiteral("portable"), QSysInfo::buildCpuArchitecture());
    lines << QStringLiteral("Windows: %1 (%2, %3), display language %4").arg(QSysInfo::prettyProductName(), QSysInfo::kernelVersion(),
        QSysInfo::currentCpuArchitecture(), QLocale::system().name());

    const QString language = QString::fromStdString(AppSettings::GetLanguageOverride(m_config));
    lines << QStringLiteral("App language: %1").arg(language.isEmpty() ? QStringLiteral("automatic") : language);

    lines << QStringLiteral("AirPlay 2: %1%2 | password: %3 | service discovery: %4").arg(
        onOff(flag("EnableAirPlay2", true)), AirPlay2::Service::IsSupported() ? QString{} : QStringLiteral(" (not supported by this build)"),
        onOff(VariantValue::Key("HasPassword").TryGet<bool>(m_config).value_or(false)),
        m_dnsSD->UsesAppleBonjour() ? QStringLiteral("Apple Bonjour") : QStringLiteral("Windows"));

    const auto latency = AppSettings::GetLatencyValues(m_config);
    const string device = VariantValue::Key("AudioDevice").TryGet<string>(m_config).value_or("default"s);
    lines << QStringLiteral("Output: %1 | exclusive mode: %2 | latency: %3 (start %4 ms, device %5 ms)").arg(
        device == "default"s ? QStringLiteral("Windows default device") : QStringLiteral("a selected device"),
        onOff(AppSettings::IsExclusiveOutput(m_config)),
        QString::fromStdString(GetLanguageManager(m_config)->GetString(AppSettings::GetLatencyPresetNameId(AppSettings::GetLatencyPreset(m_config)))),
        QString::number(latency.startFillMs), QString::number(latency.deviceBufferMs));

    const Dsp::Settings sound = AppSettings::LoadSoundSettings(m_config);
    lines << QStringLiteral("Sound: equalizer %1 | crossfeed %2 | volume leveling %3").arg(onOff(sound.eqEnabled),
        onOff(sound.crossfeedEnabled), onOff(sound.levelerEnabled));

    lines << QStringLiteral("Connection: %1%2").arg(m_connectionInfo.isEmpty() ? QStringLiteral("none right now") : m_connectionInfo,
        m_connectionInfo.isEmpty() ? QString{} : (m_isPlaying ? QStringLiteral(" (playing)") : QStringLiteral(" (paused)")));
    {
        shared_ptr<RaopServer> raopServer;
        {
            const lock_guard<mutex> guard(m_mtx);
            raopServer = m_raopServer;
        }
        const string sender = raopServer ? raopServer->GetSenderDetails() : string{};
        lines << QStringLiteral("Last sender: %1").arg(sender.empty() ? QStringLiteral("none since the start") : QString::fromStdString(sender));
    }
    lines << m_networkResult.Summary();

    lines << QStringLiteral("Media control: %1 | Windows media overlay: %2 | tray icon: %3").arg(onOff(m_mediaControlEnabled),
        onOff(flag("SystemIntegratedMultimediaControl", true)), onOff(CanHideToTray()));
    lines << QStringLiteral("Mini player: %1 (mode %2) | theme: %3 | log file: %4").arg(onOff(IsMiniPlayerEnabled()),
        QString::number(VariantValue::Key("MiniPlayerMode").TryGet<int>(m_config).value_or(0)),
        QString::number(VariantValue::Key("Theme").TryGet<int>(m_config).value_or(0)), onOff(flag("DebugLogFile", false)));
    return lines.join(QLatin1Char('\n'));
}

// the folder of the log file (SonoraPlay.log) in the Explorer
void MainDlg::OnOpenLogFolder()
{
    // (where EnableLogToFile writes it: the user's home folder)
    const QString folder = QDir::fromNativeSeparators(QString::fromLocal8Bit(GetHomeDirectoryA().c_str()));
    const QString logFile = QDir(folder).filePath(QString::fromLocal8Bit(LOG_FILE_NAME));

    if (QFileInfo::exists(logFile))
    {
        // the folder, with the log file selected
        const QString argument = QStringLiteral("/select,\"%1\"").arg(QDir::toNativeSeparators(logFile));
        const wstring parameters = argument.toStdWString();

        if (reinterpret_cast<INT_PTR>(::ShellExecuteW(nullptr, L"open", L"explorer.exe", parameters.c_str(), nullptr, SW_SHOWNORMAL)) > 32)
        {
            return;
        }
    }
    if (!QDesktopServices::openUrl(QUrl::fromLocalFile(folder)))
    {
        spdlog::error("failed to open the folder {}", folder.toStdString());
    }
}

// Widget slot: Help -> Check for updates...
void MainDlg::OnCheckForUpdates()
{
    if (!m_updateChecker || m_dialogClosed)
    {
        return;
    }
    // an update is known: the banner offers it (or shows that it waits)
    if (!m_updateVersion.isEmpty())
    {
        OfferUpdate(m_updateVersion, true);
        return;
    }
    // a click while a check is running just waits for its result
    if (!m_manualUpdateCheck.exchange(true))
    {
        m_updateChecker->CheckNow();
    }
}

// Widget slot: result of a release check (queued from the checker's thread)
void MainDlg::OnUpdateCheckFinished(int status, QString version, QString url, bool manual)
{
    if (m_dialogClosed)
    {
        return;
    }
    const auto result = static_cast<UpdateChecker::Status>(status);

    if (url.isEmpty())
    {
        url = ToQString(AppInfo::ReleasesUrl);
    }

    if (manual)
    {
        m_manualUpdateCheck = false;

        // (on top of the settings, if they are open)
        QMessageBox msgBox(m_settingsDlg && m_settingsDlg->isVisible() ? static_cast<QWidget*>(m_settingsDlg.data()) : this);

        msgBox.setWindowIcon(m_iconApp);

        if (result == UpdateChecker::Status::UpdateAvailable)
        {
            m_updateUrl = url;
            OfferUpdate(version, true);
        }
        else
        {
            const bool failed = result == UpdateChecker::Status::Failed;

            msgBox.setIcon(failed ? QMessageBox::Warning : QMessageBox::Information);
            msgBox.setText(failed ? GetString(StringID::UPDATE_FAILED) :
                GetString(StringID::UPDATE_UP_TO_DATE).arg(ToQString(AppInfo::Version)));
            msgBox.addButton(GetString(StringID::OK), QMessageBox::AcceptRole);
            msgBox.exec();
        }
        return;
    }

    // automatic check: offered unless the user has skipped the version or wants to be reminded later
    if (result != UpdateChecker::Status::UpdateAvailable ||
        !VariantValue::Key("CheckForUpdates").TryGet<bool>(m_config).value_or(true))
    {
        return;
    }
    spdlog::info("Sonora Play {} is available: {}", version.toStdString(), url.toStdString());
    m_updateUrl = url;
    OfferUpdate(version, false);
}

// an update has been found (or asked for): offers it in the banner and downloads it in the background meanwhile
void MainDlg::OfferUpdate(const QString& version, bool manual)
{
    if (m_dialogClosed || m_shutdownDone || version.isEmpty())
    {
        return;
    }
    if (m_updatePending)
    {
        // (one is on its way already: it installs once nothing plays; a newer one comes after the restart)
        if (manual)
        {
            ShowUpdateBanner();
        }
        return;
    }
    if (version != m_updateVersion)
    {
        m_readyPath.clear();
        m_updateAccepted = false;
    }
    m_updateVersion = version;

    if (!manual)
    {
        // "Skip this version", "Remind me later"
        if (VariantValue::Key("UpdateSkippedVersion").TryGet<string>(m_config).value_or(string{}) == version.toStdString())
        {
            spdlog::info("update: {} has been skipped", version.toStdString());
            UpdateUpdateEntries();
            return;
        }
        const int64_t remindAfter = VariantValue::Key("UpdateRemindAfter").TryGet<int64_t>(m_config).value_or(0);

        if (static_cast<int64_t>(::time(nullptr)) < remindAfter)
        {
            spdlog::info("update: {} is reminded of later", version.toStdString());
            UpdateUpdateEntries();
            return;
        }
    }
    // (then "Update" installs it at once)
    if (m_readyPath.isEmpty())
    {
        DownloadUpdate(version);
    }
    UpdateUpdateEntries();
    ShowUpdateBanner();
}

// the banner in the state of the update: offered, downloading, or waiting until nothing plays
void MainDlg::ShowUpdateBanner()
{
    if (m_dialogClosed || m_updateVersion.isEmpty())
    {
        return;
    }
    if (!m_updateBanner)
    {
        auto* banner = new ui::UpdateBanner;
        banner->setWindowTitle(ToQString(AppInfo::Name));
        banner->SetButtonTexts(GetString(StringID::BUTTON_UPDATE), GetString(StringID::BUTTON_REMIND_LATER),
            GetString(StringID::BUTTON_SKIP_VERSION), GetString(StringID::BUTTON_INSTALL_NOW),
            GetString(StringID::UPDATE_RELEASE_NOTES), GetString(StringID::CLOSE));

        connect(banner, &ui::UpdateBanner::UpdateClicked, this, [this]() { StartUpdate(m_updateVersion); });
        connect(banner, &ui::UpdateBanner::LaterClicked, this, [this]() { RemindUpdateLater(); });
        connect(banner, &ui::UpdateBanner::SkipClicked, this, [this]() { SkipUpdate(); });
        connect(banner, &ui::UpdateBanner::InstallNowClicked, this, [this]() { FinishUpdate(); });
        connect(banner, &ui::UpdateBanner::NotesClicked, this, [this]()
            {
                OnOpenUrl(m_updateUrl.isEmpty() ? ToQString(AppInfo::ReleasesUrl) : m_updateUrl);
            });
        m_updateBanner = banner;
    }
    const QString title = GetString(StringID::UPDATE_AVAILABLE_TITLE);

    if (m_updatePending)
    {
        m_updateBanner->SetMode(ui::UpdateBanner::Mode::Waiting, title, GetString(StringID::UPDATE_WAITING).arg(m_updateVersion));
    }
    else if (m_updateAccepted)
    {
        m_updateBanner->SetMode(ui::UpdateBanner::Mode::Downloading, title, GetString(StringID::UPDATE_DOWNLOADING).arg(m_updateVersion));
    }
    else
    {
        m_updateBanner->SetMode(ui::UpdateBanner::Mode::Offer, title,
            GetString(StringID::UPDATE_BANNER_TEXT).arg(m_updateVersion, ToQString(AppInfo::Version)));
    }
    // above the mini player, if it's in the same corner
    const QRect avoid = m_miniPlayer && m_miniPlayer->isVisible() ? m_miniPlayer->geometry() : QRect{};
    m_updateBanner->Place(isVisible() ? static_cast<QWidget*>(this) : nullptr, avoid);
    m_updateBanner->show();
    m_updateBanner->raise();
}

void MainDlg::HideUpdateBanner()
{
    if (m_updateBanner)
    {
        m_updateBanner->hide();
    }
}

// "Update" (the banner, the tray, the settings): downloads (if needed) and installs once nothing plays
void MainDlg::StartUpdate(QString version)
{
    if (m_dialogClosed || m_shutdownDone || version.isEmpty())
    {
        return;
    }
    if (m_updatePending)
    {
        // (waits until nothing plays: only "Install now" installs it right away)
        ShowUpdateBanner();
        return;
    }
    if (version != m_updateVersion)
    {
        m_readyPath.clear();
        m_updateVersion = version;
    }
    m_updateAccepted = true;

    if (VariantValue::Key("UpdateSkippedVersion").TryGet<string>(m_config).value_or(string{}) == version.toStdString())
    {
        VariantValue::Key("UpdateSkippedVersion").Remove(m_config);
    }
    if (!m_readyPath.isEmpty() && QFileInfo::exists(m_readyPath))
    {
        ProceedUpdate();
        return;
    }
    DownloadUpdate(version);
    ShowUpdateBanner();
}

// downloads the update (the setup, or the zip of a portable copy) in the background
void MainDlg::DownloadUpdate(const QString& version)
{
    if (!m_updater || m_dialogClosed)
    {
        return;
    }
    if (m_updater->IsBusy())
    {
        if (QString::fromStdString(m_updater->Version()) == version)
        {
            // (the running download goes on)
            return;
        }
        m_updater->Cancel();
    }
    m_readyPath.clear();

    wchar_t exe[MAX_PATH * 2]{};
    ::GetModuleFileNameW(nullptr, exe, MAX_PATH * 2);

    if (!m_updater->Download(version.toStdString(), Updater::KindOf(exe)))
    {
        OnUpdateDownloaded(static_cast<int>(Updater::Result::DownloadFailed), {}, version, 0, {});
    }
}

// Widget slot: the download has finished (queued from the updater's thread)
void MainDlg::OnUpdateDownloaded(int result, QString path, QString version, int kind, QString sha256)
{
    if (m_dialogClosed || m_shutdownDone || version != m_updateVersion)
    {
        return;
    }
    const auto status = static_cast<Updater::Result>(result);

    if (status == Updater::Result::Cancelled)
    {
        return;
    }
    if (status != Updater::Result::Ok)
    {
        // (a download in advance just failed: "Update" tries again)
        if (m_updateAccepted)
        {
            m_updateAccepted = false;
            HideUpdateBanner();
            ShowUpdateError(result);
        }
        return;
    }
    m_readyPath = path;
    m_readyKind = kind;
    m_readyHash = sha256;
    UpdateUpdateEntries();

    if (m_updateAccepted)
    {
        ProceedUpdate();
    }
}

// The downloaded update waits in %TEMP% until "Update" is clicked and nothing plays, maybe for hours: it's run only
// if it's still the file which has been checked.
static bool IsCheckedUpdate(const QString& path, const QString& sha256)
{
    return !sha256.isEmpty() && QString::fromStdString(Updater::Sha256OfFile(path.toStdWString())) == sha256;
}

// Prepares the installation of the downloaded update. The music isn't interrupted: it's installed once nothing plays.
//  - installed with the setup: the setup is started then (Windows asks for administrator rights); once it runs with
//    them, it tells so (the ready file), Sonora Play quits, the setup installs and starts it again
//  - portable: the exe is replaced right away (the running one goes on), Sonora Play starts the new one when it quits
void MainDlg::ProceedUpdate()
{
    m_updateAccepted = false;

    if (m_readyPath.isEmpty() || m_dialogClosed || m_updatePending)
    {
        return;
    }
    if (static_cast<Updater::Kind>(m_readyKind) == Updater::Kind::Portable)
    {
        if (!IsCheckedUpdate(m_readyPath, m_readyHash))
        {
            spdlog::warn("update: the downloaded file has changed since it was checked");
            QFile::remove(m_readyPath);
            m_readyPath.clear();
            HideUpdateBanner();
            ShowUpdateError(static_cast<int>(Updater::Result::ChecksumFailed));
            return;
        }
        wchar_t exe[MAX_PATH * 2]{};
        ::GetModuleFileNameW(nullptr, exe, MAX_PATH * 2);
        wstring error;

        if (!Updater::ReplacePortableExe(m_readyPath.toStdWString(), exe, m_updateVersion.toStdString(), error))
        {
            spdlog::warn("update: {}", QString::fromStdWString(error).toStdString());
            HideUpdateBanner();
            ShowUpdateError(-1);
            return;
        }
        spdlog::info("update: the exe has been replaced by {}", m_updateVersion.toStdString());

        // (the new exe is in place: it's the one which starts next time, also if the user quits meanwhile)
        VariantValue::Key("UpdateInstalling").Set(m_config, m_updateVersion.toStdString());
        PersistSettings();
    }
    m_updatePending = true;
    UpdateUpdateEntries();

    // when did something play last? (with a sender connected, always 10 s of quiet: not right away between two
    // tracks or while it buffers)
    m_updateClock.start();
    m_lastPlayingMs = m_isPlaying || m_sessionActive ? 0 : -UpdateIdleDelayMs;

    if (!m_updateIdleTimer)
    {
        m_updateIdleTimer = new QTimer(this);
        m_updateIdleTimer->setInterval(1000);
        connect(m_updateIdleTimer, &QTimer::timeout, this, [this]() { CheckUpdateIdle(); });
    }
    m_updateIdleTimer->start();
    CheckUpdateIdle();

    if (m_updatePending && !m_setupProcess)
    {
        // music plays: "installs as soon as the music stops" (and "Install now")
        ShowUpdateBanner();
        QTimer::singleShot(10000, this, [this]()
            {
                if (m_updateBanner && m_updateBanner->GetMode() == ui::UpdateBanner::Mode::Waiting)
                {
                    HideUpdateBanner();
                }
            });
    }
}

// (timer) the update waits until nothing has played for a while: paused, stopped, or no sender;
// then, the setup runs: Sonora Play quits once the setup has administrator rights
void MainDlg::CheckUpdateIdle()
{
    if (!m_updatePending)
    {
        return;
    }
    if (m_setupProcess)
    {
        if (QFileInfo::exists(QString::fromStdWString(Updater::SetupReadyFile())))
        {
            spdlog::info("update: the setup runs, quitting for it");
            QuitForUpdate();
        }
        else if (Updater::HasEnded(m_setupProcess))
        {
            // the user has said no to Windows (or the setup couldn't start): offered again, quietly
            spdlog::info("update: the setup has ended without installing");
            Updater::CloseProcess(m_setupProcess);
            m_updatePending = false;
            VariantValue::Key("UpdateInstalling").Remove(m_config);
            PersistSettings();

            if (m_updateIdleTimer)
            {
                m_updateIdleTimer->stop();
            }
            UpdateUpdateEntries();
            ShowUpdateBanner();
        }
        return;
    }
    const qint64 now = m_updateClock.elapsed();

    if (m_isPlaying)
    {
        m_lastPlayingMs = now;
        return;
    }
    // (a short gap between two tracks doesn't count)
    if (now - m_lastPlayingMs >= UpdateIdleDelayMs)
    {
        spdlog::info("update: nothing plays, installing {}", m_updateVersion.toStdString());
        FinishUpdate();
    }
}

// installs now: starts the setup (then waits until it runs, see CheckUpdateIdle), or quits for the new exe
void MainDlg::FinishUpdate()
{
    if (!m_updatePending || m_dialogClosed || m_setupProcess)
    {
        return;
    }
    if (static_cast<Updater::Kind>(m_readyKind) == Updater::Kind::Portable)
    {
        wchar_t exe[MAX_PATH * 2]{};
        ::GetModuleFileNameW(nullptr, exe, MAX_PATH * 2);
        m_relaunchCommand = L"\"" + wstring(exe) + L"\"" + RelaunchArguments();
        QuitForUpdate();
        return;
    }
    if (!IsCheckedUpdate(m_readyPath, m_readyHash))
    {
        // (nothing which has been put in its place is started, least of all with administrator rights)
        spdlog::warn("update: the downloaded setup has changed since it was checked");
        QFile::remove(m_readyPath);
        m_readyPath.clear();
        m_updatePending = false;

        if (m_updateIdleTimer)
        {
            m_updateIdleTimer->stop();
        }
        HideUpdateBanner();
        UpdateUpdateEntries();
        ShowUpdateError(static_cast<int>(Updater::Result::ChecksumFailed));
        return;
    }
    const wstring readyFile = Updater::SetupReadyFile();
    ::DeleteFileW(readyFile.c_str());

    if (m_updateBanner)
    {
        // (Windows asks for administrator rights now)
        m_updateBanner->SetMode(ui::UpdateBanner::Mode::Message, GetString(StringID::UPDATE_AVAILABLE_TITLE),
            GetString(StringID::UPDATE_INSTALLING));
        m_updateBanner->show();
    }
    VariantValue::Key("UpdateInstalling").Set(m_config, m_updateVersion.toStdString());
    PersistSettings();

    spdlog::info("update: starting the setup of {}", m_updateVersion.toStdString());
    unsigned long error = 0;

    if (!Updater::StartInstaller(m_readyPath.toStdWString(), Updater::InstallerArguments(readyFile, RelaunchArguments(false)),
        m_setupProcess, error))
    {
        spdlog::warn("update: the setup didn't start ({})", error);
        VariantValue::Key("UpdateInstalling").Remove(m_config);
        PersistSettings();
        m_updatePending = false;

        if (m_updateIdleTimer)
        {
            m_updateIdleTimer->stop();
        }
        HideUpdateBanner();
        UpdateUpdateEntries();
        ShowUpdateError(-1);
    }
    // (CheckUpdateIdle sees when it runs)
}

// quits for the update (queued: this may be called from a click on the banner, which is deleted by the shutdown)
void MainDlg::QuitForUpdate()
{
    m_updatePending = false;

    if (m_updateIdleTimer)
    {
        m_updateIdleTimer->stop();
    }
    HideUpdateBanner();
    QTimer::singleShot(0, this, [this]() { OnQuit(); });
}

// the arguments to start again with: this copy's settings ("-config=x"), in the tray if the window is hidden
std::wstring MainDlg::RelaunchArguments(bool leadingSpace) const
{
    wstring arguments;

    if (!m_strConfigName.empty())
    {
        arguments += L"-config=" + QString::fromStdString(m_strConfigName).toStdWString();
    }
    if (m_isHidden && CanHideToTray())
    {
        arguments += (arguments.empty() ? L"" : L" ") + wstring(L"--background");
    }
    return arguments.empty() || !leadingSpace ? arguments : L" " + arguments;
}

std::wstring MainDlg::RelaunchCommand() const
{
    return m_relaunchCommand;
}

// "Remind me later" (or the banner closed): again in a day
void MainDlg::RemindUpdateLater()
{
    HideUpdateBanner();

    if (m_updatePending || m_updateAccepted)
    {
        // (it installs once nothing plays anyway; "Update" has been clicked and it's still being downloaded:
        // closing the banner with the progress doesn't take the click back)
        return;
    }
    VariantValue::Key("UpdateRemindAfter").Set(m_config, static_cast<int64_t>(::time(nullptr)) + 24 * 60 * 60);
    PersistSettings();
}

// "Skip this version": not offered again by itself (a newer one is; "Check for updates" still offers it)
void MainDlg::SkipUpdate()
{
    HideUpdateBanner();

    if (m_updatePending)
    {
        return;
    }
    m_updateAccepted = false;
    VariantValue::Key("UpdateSkippedVersion").Set(m_config, m_updateVersion.toStdString());
    PersistSettings();

    if (m_updater)
    {
        m_updater->Cancel();
    }
    if (!m_readyPath.isEmpty())
    {
        QFile::remove(m_readyPath);
        m_readyPath.clear();
    }
    UpdateUpdateEntries();
}

// "Update to x" in the tray menu and on the About page, while an update is known (and not skipped)
void MainDlg::UpdateUpdateEntries()
{
    const bool skipped = VariantValue::Key("UpdateSkippedVersion").TryGet<string>(m_config).value_or(string{}) ==
        m_updateVersion.toStdString();
    const bool available = !m_updateVersion.isEmpty() && (!skipped || m_updatePending);

    if (m_trayUpdateAction)
    {
        m_trayUpdateAction->setText(m_updatePending ? GetString(StringID::BUTTON_INSTALL_NOW) :
            GetString(StringID::MENU_UPDATE_TO).arg(m_updateVersion));
        m_trayUpdateAction->setVisible(available);
    }
    if (m_settingsDlg)
    {
        m_settingsDlg->SetUpdateVersion(available ? m_updateVersion : QString{});
    }
}

// the update couldn't be downloaded or installed: the release page is the way out
void MainDlg::ShowUpdateError(int result)
{
    int text = StringID::UPDATE_NOT_INSTALLED;

    switch (static_cast<Updater::Result>(result))
    {
    case Updater::Result::DownloadFailed:
        text = StringID::UPDATE_DOWNLOAD_FAILED;
        break;

    case Updater::Result::ChecksumFailed:
        text = StringID::UPDATE_CHECKSUM_FAILED;
        break;

    case Updater::Result::SignatureFailed:
        text = StringID::UPDATE_SIGNATURE_FAILED;
        break;

    default:
        break;
    }
    QMessageBox msgBox(m_settingsDlg && m_settingsDlg->isVisible() ? static_cast<QWidget*>(m_settingsDlg.data()) : this);
    msgBox.setWindowIcon(m_iconApp);
    msgBox.setIcon(QMessageBox::Warning);
    msgBox.setText(GetString(text));
    QPushButton* download = msgBox.addButton(GetString(StringID::BUTTON_DOWNLOAD), QMessageBox::AcceptRole);
    msgBox.addButton(GetString(StringID::CLOSE), QMessageBox::RejectRole);
    msgBox.exec();

    if (msgBox.clickedButton() == download && !m_dialogClosed)
    {
        OnOpenUrl(m_updateUrl.isEmpty() ? ToQString(AppInfo::ReleasesUrl) : m_updateUrl);
    }
}

// after the restart of an update: tells that it has been installed, removes what it left behind
void MainDlg::CheckFinishedUpdate()
{
    if (m_dialogClosed)
    {
        return;
    }
    wchar_t exe[MAX_PATH * 2]{};
    ::GetModuleFileNameW(nullptr, exe, MAX_PATH * 2);

    // (not while an update is on its way)
    if (!m_updatePending && !(m_updater && m_updater->IsBusy()))
    {
        Updater::CleanUp(exe);
    }
    const auto installing = VariantValue::Key("UpdateInstalling").TryGet<string>(m_config);

    if (!installing.has_value())
    {
        return;
    }
    VariantValue::Key("UpdateInstalling").Remove(m_config);
    PersistSettings();

    if (UpdateChecker::CompareVersions(*installing, AppInfo::Version) != 0)
    {
        spdlog::warn("update: {} wasn't installed, this is {}", *installing, AppInfo::Version);
        return;
    }
    spdlog::info("update: {} has been installed", AppInfo::Version);
    const QString title = ToQString(AppInfo::Name);
    const QString text = GetString(StringID::UPDATE_DONE).arg(ToQString(AppInfo::Version));

    if (m_bUseWinToast)
    {
        WinToastTemplate toastMessage(WinToastTemplate::Text02);
        toastMessage.setTextField(title.toStdWString(), WinToastTemplate::FirstLine);
        toastMessage.setTextField(text.toStdWString(), WinToastTemplate::SecondLine);
        toastMessage.setAudioOption(WinToastTemplate::AudioOption::Silent);

        // Note: the handler is owned by WinToast and may outlive this dialog,
        // its callbacks are invoked on a WinRT thread.
        class DoneToastHandler
            : public IWinToastHandler
        {
        public:
            explicit DoneToastHandler(shared_ptr<ToastActivationTarget> target)
                : m_target{ std::move(target) }
            {
            }

        protected:
            void toastActivated() const override
            {
                Activate();
            }

            void toastActivated(int) const override
            {
                Activate();
            }

            void toastActivated(std::wstring) const override
            {
                Activate();
            }

            void toastDismissed(WinToastDismissalReason) const override
            {
            }

            void toastFailed() const override
            {
            }

        private:
            void Activate() const noexcept
            {
                if (m_target)
                {
                    m_target->Activate();
                }
            }

            const shared_ptr<ToastActivationTarget> m_target;
        };
        if (WinToast::instance()->showToast(toastMessage, new DoneToastHandler(m_toastActivationTarget)) >= 0)
        {
            return;
        }
    }
    if (m_systemTray && m_systemTray->isVisible() && QSystemTrayIcon::supportsMessages())
    {
        m_trayMessageUrl.clear();
        m_systemTray->showMessage(title, text, m_iconApp);
    }
}

// Widget slot: opens a page of our GitHub repository in the browser
void MainDlg::OnOpenUrl(QString url)
{
    const QUrl link(url, QUrl::StrictMode);

    // the URL may come from the network: https://github.com only
    if (link.isValid() && link.scheme() == QStringLiteral("https") &&
        link.host().compare(QStringLiteral("github.com"), Qt::CaseInsensitive) == 0)
    {
        if (!QDesktopServices::openUrl(link))
        {
            spdlog::error("failed to open {}", url.toStdString());
        }
    }
    else
    {
        spdlog::warn("refusing to open the URL {}", url.toStdString());
    }
}
