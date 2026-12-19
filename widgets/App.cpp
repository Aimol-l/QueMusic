#include "App.h"

#include "AppSettings.h"
#include "Config.h"
#include "daemon/ProcessMode.h"
#include "desktopwidgets/DesktopWidgetsController.h"
#include "Favorites.h"
#include "ipc/IpcClient.h"
#include "ipc/IpcProtocol.h"
#include "platform/hotkeys/GlobalShortcutManager.h"
#include "platform/media/MediaSession.h"
#include "Style.h"
#include "SystemTrayManager.h"

#include "audio/AudioEngine.h"
#include "playback/Playback.h"

#include <QCoreApplication>
#include <QDebug>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QEvent>
#include <QProcess>
#include <QQuickWindow>
#include <QTimer>
#include <QUrl>

#if defined(Q_OS_MACOS)
#include "platform/mac/MacAppLifecycle.h"
#elif defined(Q_OS_WIN)
#include "platform/WindowsForeground.h"
#endif

namespace {
App *s_instance = nullptr;

const QStringList &audioExtensions()
{
    static const QStringList extensions = {
        QStringLiteral("mp3"), QStringLiteral("flac"), QStringLiteral("wav"),
        QStringLiteral("m4a"), QStringLiteral("aac"), QStringLiteral("ogg"),
        QStringLiteral("oga"), QStringLiteral("opus"), QStringLiteral("ape"),
        QStringLiteral("wma"), QStringLiteral("aiff"), QStringLiteral("aif"),
        QStringLiteral("mka")
    };
    return extensions;
}
}

App *App::create(QQmlEngine *engine, QJSEngine *)
{
    if (!s_instance) {
        s_instance = new App(engine);
        QQmlEngine::setObjectOwnership(s_instance, QQmlEngine::CppOwnership);
        s_instance->initTray();
    }
    return s_instance;
}

App *App::instance()
{
    return s_instance;
}

App::App(QQmlEngine *engine)
    : QObject(engine)
    , m_engine(engine)
    , m_component(new QQmlComponent(engine, QUrl(QStringLiteral("qrc:/QueMusic/main.qml")), this))
{
    if (m_component->isError())
        qWarning() << "[App] main.qml:" << m_component->errors();

    if (isUiClient()) {
        connect(IpcClient::instance(), &IpcClient::eventReceived, this, &App::onIpcEvent);
        connect(IpcClient::instance(), &IpcClient::disconnected, this, [this] {
            if (!m_quitting && !m_closingUi) {
                qInfo() << "[App] Daemon IPC 已断开，退出 UI 进程";
                m_quitting = true;
                armUiExitSafetyNet();
                QCoreApplication::exit(0);
#if defined(Q_OS_MACOS)
                MacAppLifecycle::wakeEventLoop();
#endif
            }
        });
    } else {
        m_media = new MediaSession(this);
        connect(m_media, &MediaSession::availableChanged,
                this, &App::mediaControlsAvailableChanged);
        connect(m_media, &MediaSession::enabledChanged,
                this, &App::mediaControlsEnabledChanged);
        connect(m_media, &MediaSession::raiseRequested, this, &App::showMainWindow);
        connect(m_media, &MediaSession::quitRequested, this, &App::quit);

        // 单进程宿主模式同样注册系统全局快捷键；收藏切换后本进程模型直接 reload
        m_hotkeys = new GlobalShortcutManager(this);
        connect(m_hotkeys, &GlobalShortcutManager::favoriteToggled,
                this, &FavoritesModel::reloadAll);
        connect(m_hotkeys, &GlobalShortcutManager::mainWindowToggleRequested,
                this, &App::toggleMainWindow);
    }

#if defined(Q_OS_MACOS)
    // macOS 原生生命周期（saypick 同款）：NSApp.delegate 换成转发代理——
    // - 点击 Dock 图标（applicationShouldHandleReopen）恢复主窗口。Qt 默认实现
    //   只会把"现有可见窗口"提前台；主窗口收进托盘销毁后点 Dock 无响应。
    // - Cmd+Q / Dock 右键退出 / 系统注销（applicationShouldTerminate）转回
    //   quit() 走优雅退出（保存窗口几何、播放队列，停播放器），而不是 Qt 默认
    //   terminate 直接结束事件循环跳过这些保存。
    if (!MacAppLifecycle::installDelegate(
            [this] {
                if (!m_quitting)
                    showMainWindow();
            },
            [this] { quit(); }))
        qWarning() << "[App] macOS Dock/Cmd+Q 生命周期代理安装失败";
#endif

    if (!isUiClient())
        QTimer::singleShot(400, this, &App::playStartupFile);

    // 换字体：排队刷新，避免在 QML 赋值调用栈里改界面对象
    auto *style = Style::instance();
    const auto scheduleFontRefresh = [this] {
        QTimer::singleShot(0, this, &App::onGlobalFontChanged);
    };
    connect(style, &Style::globalFontChanged, this, scheduleFontRefresh);
    connect(style, &Style::fontStyleChanged, this, scheduleFontRefresh);

    // 延迟变档（「轻量程度」配套）：关窗驻留后延迟升级到更轻档位，任何一次窗口
    // 恢复显示都会取消；驻留期间设置被修改时经 Config 信号重新评估
    m_escalationTimer.setSingleShot(true);
    connect(&m_escalationTimer, &QTimer::timeout, this, &App::onEscalationTimerFired);
    if (Config *config = Config::instance()) {
        const auto rearm = [this] { armEscalationTimer(); };
        connect(config, &Config::lightweightLevelChanged, this, rearm);
        connect(config, &Config::escalationEnabledChanged, this, rearm);
        connect(config, &Config::escalationDelaySecChanged, this, rearm);
        connect(config, &Config::escalationTargetLevelChanged, this, rearm);
    }
}

App::~App()
{
    if (m_media)
        m_media->shutdown();
    if (m_hotkeys)
        m_hotkeys->shutdown();
}

void App::applyHelloPayload(const QCborMap &payload)
{
    if (!isUiClient())
        return;

    if (payload.contains(QStringLiteral("trayAvailable")))
        m_remoteTrayAvailable = payload.value(QStringLiteral("trayAvailable")).toBool(true);

    applyRemoteMediaControls(payload);
}

void App::applyRemoteMediaControls(const QCborMap &payload)
{
    bool avail = m_remoteMediaAvailable;
    if (payload.contains(QStringLiteral("mediaControlsAvailable")))
        avail = payload.value(QStringLiteral("mediaControlsAvailable")).toBool(false);
    else if (payload.contains(QStringLiteral("available")))
        avail = payload.value(QStringLiteral("available")).toBool(false);

    bool enabled = m_remoteMediaEnabled;
    if (payload.contains(QStringLiteral("mediaControlsEnabled")))
        enabled = payload.value(QStringLiteral("mediaControlsEnabled")).toBool(false);
    else if (payload.contains(QStringLiteral("enabled")))
        enabled = payload.value(QStringLiteral("enabled")).toBool(false);

    QString name = m_remoteMediaName;
    if (payload.contains(QStringLiteral("mediaControlsName")))
        name = payload.value(QStringLiteral("mediaControlsName")).toString();
    else if (payload.contains(QStringLiteral("backendName")))
        name = payload.value(QStringLiteral("backendName")).toString();

    if (m_remoteMediaAvailable != avail) {
        m_remoteMediaAvailable = avail;
        emit mediaControlsAvailableChanged();
    }
    if (m_remoteMediaEnabled != enabled) {
        m_remoteMediaEnabled = enabled;
        emit mediaControlsEnabledChanged();
    }
    if (m_remoteMediaName != name) {
        m_remoteMediaName = name;
        emit mediaControlsNameChanged();
    }
}

void App::onIpcEvent(const QString &event, const QCborMap &payload)
{
    if (event == IpcEvent::AppRaise) {
        showMainWindow();
    } else if (event == IpcEvent::AppToggleMainWindow) {
        toggleMainWindow();
    } else if (event == IpcEvent::AppQuit) {
        if (m_quitting)
            return;
        m_quitting = true;
        saveWindow();
        if (m_window) {
            QQuickWindow *window = m_window;
            m_window = nullptr;
            window->hide();
            window->releaseResources();
            window->deleteLater();
        }
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        armUiExitSafetyNet();
        QCoreApplication::exit(0);
#if defined(Q_OS_MACOS)
        MacAppLifecycle::wakeEventLoop();
#endif
    } else if (event == IpcEvent::AppMediaControlsChanged) {
        applyRemoteMediaControls(payload);
    } else if (event == IpcEvent::FavoritesChanged) {
        // 宿主侧改了收藏（全局快捷键收藏等），提示本进程收藏模型重读数据库
        FavoritesModel::reloadAll();
    }
}

bool App::mediaControlsAvailable() const
{
    if (isUiClient())
        return m_remoteMediaAvailable;
    return m_media && m_media->available();
}

bool App::mediaControlsEnabled() const
{
    if (isUiClient())
        return m_remoteMediaEnabled;
    return m_media && m_media->enabled();
}

void App::setMediaControlsEnabled(bool on)
{
    if (isUiClient()) {
        if (m_remoteMediaEnabled != on) {
            m_remoteMediaEnabled = on;
            emit mediaControlsEnabledChanged();
        }
        IpcClient::instance()->notify(IpcMethod::AppSetMediaControlsEnabled, {
            {QStringLiteral("enabled"), on}
        });
        return;
    }
    if (m_media)
        m_media->setEnabled(on);
}

QString App::mediaControlsName() const
{
    if (isUiClient())
        return m_remoteMediaName;
    return m_media ? m_media->backendName() : QString();
}

bool App::hasOtherVisibleWindows() const
{
    const QWindowList windows = QGuiApplication::topLevelWindows();
    for (QWindow *w : windows) {
        if (!w || w == m_window)
            continue;
        if (!w->isVisible())
            continue;
        if (w->property("isInternalAnchor").toBool())
            continue;
        return true;
    }
    return false;
}

void App::watchFloatingWindowsForAutoExit()
{
    const QWindowList windows = QGuiApplication::topLevelWindows();
    for (QWindow *w : windows) {
        if (!w || w == m_window || !w->isVisible() || w->property("isInternalAnchor").toBool())
            continue;
        if (m_watchedFloatingWindows.contains(w))
            continue;
        m_watchedFloatingWindows.insert(w);
        connect(w, &QWindow::visibleChanged, this, [this](bool visible) {
            if (!visible)
                checkAutoExitAfterFloatingClose();
        });
        connect(w, &QObject::destroyed, this, [this, obj = static_cast<QObject *>(w)] {
            m_watchedFloatingWindows.remove(obj);
            checkAutoExitAfterFloatingClose();
        });
    }
}

void App::checkAutoExitAfterFloatingClose()
{
    if (!isUiClient() || m_quitting || m_closingUi || m_window || m_collapsing)
        return;
    // 低档驻留：主窗口已销毁、浮窗也全关，进程仍按档位常驻，不退出
    if (Config::instance()->lightweightLevel() == LightweightLevel::Low)
        return;
    if (!hasOtherVisibleWindows())
        QTimer::singleShot(0, this, [this] { exitUiToTray(); });
}

// UI 进程退出兜底（macOS）：「事件循环退出 → QML 引擎销毁 → 进程结束」链路
// 偶发卡在销毁竞态里（低概率，实测一轮会话 8 次关窗中出现 1 次），进程会以
// 「无窗口 Foreground」形态残留——Dock 里留下带运行圆点的图标，点击它还会
// 经 LaunchServices 再拉起一个实例，造成双图标。两道保险让这个症状在结构上
// 不可能出现：
//   1) 主动把激活策略切到 Accessory：Dock 图标立刻消失，即使进程卡住也不会
//      残留图标与圆点；
//   2) 挂一个不依赖 Qt 事件循环的外部看门狗：4 秒后本进程若还活着（正常
//      1 秒内退完）就强杀。UI 进程不落盘业务数据（窗口几何已在 saveWindow
//      持久化，播放/队列状态由 Daemon 持有），强杀无副作用。
// 看门狗先核对 pid 对应的命令行仍是 QueMusic 再杀，避免 pid 复用误伤。
void App::armUiExitSafetyNet()
{
#if defined(Q_OS_MACOS)
    MacAppLifecycle::setDockIconVisible(false);
    const qint64 pid = QCoreApplication::applicationPid();
    QProcess::startDetached(
        QStringLiteral("/bin/sh"),
        {QStringLiteral("-c"),
         QStringLiteral("sleep 4; ps -p %1 -o command= 2>/dev/null | grep -q QueMusic"
                        " && kill -9 %1")
             .arg(pid)});
#endif
}

void App::exitUiToTray(bool respawn)
{
    if (!isUiClient() || m_quitting || m_closingUi)
        return;
    m_closingUi = true;
    saveWindow();

    if (m_window) {
        QQuickWindow *window = m_window;
        m_window = nullptr;
        window->hide();
        window->releaseResources();
        window->deleteLater();
    }

    if (IpcClient::instance()->isConnected()) {
        // respawn=false：预热替补延迟自退用——daemon 不得再次拉起替补，否则
        // 「换血 → 延迟自退 → 再换血」会无限循环
        IpcClient::instance()->call(IpcMethod::AppUiClosing,
                                    {{QStringLiteral("respawn"), respawn}}, 500);
        IpcClient::instance()->disconnectFromServer();
    }

    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    qInfo() << "[App][生命周期] exitUiToTray: 即将 exit(0)";
    armUiExitSafetyNet();
    QCoreApplication::exit(0);
#if defined(Q_OS_MACOS)
    MacAppLifecycle::wakeEventLoop();
#endif
}

void App::requestClose()
{
    // 全平台统一遵循「关闭主窗口后驻留托盘」开关（Config.closeToManage）：
    // 关闭开关时点窗口关闭直接退出整个应用；开启且托盘可用时按「轻量程度」驻留后台——
    //   无=仅隐藏窗口（QML 树存活，重开瞬时）；低=销毁窗口进程驻留（热重建）；
    //   高=换血（UI 进程退出，daemon 依档位拉起预热替补）；极高=UI 进程退出（现状）。
    // macOS 各档统一切 Accessory 撤掉 Dock 图标与运行圆点。
    const bool closeToTray = Config::instance()->closeToManage() && trayAvailable();

    if (!closeToTray) {
        quit();
        return;
    }

    const int level = Config::instance()->lightweightLevel();

    if (!isUiClient()) {
        // 单进程宿主承载播放/托盘，不能退出：无档仅隐藏窗口，其余档位统一钳制为
        // 「销毁窗口、进程驻留」（与多进程的低档同路径）
        if (level == LightweightLevel::None)
            QTimer::singleShot(0, this, &App::hideMainWindow);
        else
            QTimer::singleShot(0, this, &App::collapseToTray);
        return;
    }

    // MV 窗等浮窗位于 UI 进程内，进程退出/换血会带走它们：此时无论档位一律降级为
    // 销毁主窗口驻留，浮窗全关后由 checkAutoExitAfterFloatingClose 按档位收尾。
    // 「无」档只隐藏主窗口，与浮窗互不影响，不受此限制。
    if (level != LightweightLevel::None && hasOtherVisibleWindows()) {
        watchFloatingWindowsForAutoExit();
        QTimer::singleShot(0, this, &App::collapseToTray);
        return;
    }

    switch (level) {
    case LightweightLevel::None:
        QTimer::singleShot(0, this, &App::hideMainWindow);
        break;
    case LightweightLevel::Low:
        QTimer::singleShot(0, this, &App::collapseToTray);
        break;
    case LightweightLevel::High:
    case LightweightLevel::Ultra:
    default:
        QTimer::singleShot(0, this, [this] { exitUiToTray(); });
        break;
    }
}

// 主窗口显隐切换（全局快捷键 mainWindow）：「隐」不是隐藏窗口，而是复用窗口关闭的
// 同一条路径（requestClose → 关窗销毁 / 退出 UI 进程或整个应用，遵循 closeToManage 开关）；
// 不可见、已销毁或最小化时走 showMainWindow 恢复。收起进行中（m_window 已置空）时
// showMainWindow 经 m_showPending 在销毁完成后接力显示。
void App::toggleMainWindow()
{
    if (m_window && m_window->isVisible() && m_window->visibility() != QWindow::Minimized) {
        requestClose();
        return;
    }
    showMainWindow();
}

void App::showMainWindow()
{
    if (m_quitting)
        return;
    if (m_collapsing) {
        m_showPending = true;
        return;
    }
    // 窗口恢复显示即取消「延迟变档」：用户回来了，驻留降级作废
    m_escalationTimer.stop();
    if (m_window) {
#if defined(Q_OS_MACOS)
        // 主窗口可见即恢复常规应用形态（Dock 图标回归并激活应用）
        MacAppLifecycle::setDockIconVisible(true);
#endif
        if (!m_window->isVisible() || m_window->visibility() == QWindow::Minimized)
            m_window->showNormal();
        m_window->raise();
        m_window->requestActivate();
#if defined(Q_OS_WIN)
        // 双进程模式下唤起请求经 daemon IPC 转发，UI 进程通常不持有前台资格，
        // raise/requestActivate 会被系统拒绝（主窗口留在底层、任务栏图标闪烁）。
        // daemon 侧已在 AppRaise 前转授资格，这里再以原生激活兜底，单进程模式与
        // 资格转授失效的时序场景一并覆盖。
        WindowsForeground::activateWindow(m_window);
#elif defined(Q_OS_MACOS)
        MacAppLifecycle::activateApplication();
#endif
        return;
    }

    // 热重建/冷启动共用此处；耗时打点用于对比「轻量程度」各档的重开成本
    QElapsedTimer createClock;
    createClock.start();
    QObject *object = m_component->create();
    qInfo() << "[App][生命周期] main.qml 重建耗时" << createClock.elapsed() << "ms";
    m_window = qobject_cast<QQuickWindow *>(object);
    if (!m_window) {
        delete object;
        qWarning() << "[App] main.qml create failed";
        return;
    }
    QQmlEngine::setObjectOwnership(m_window, QQmlEngine::CppOwnership);

    if (!m_pendingGeometry.isEmpty()) {
        m_window->setGeometry(m_pendingGeometry);
        m_pendingGeometry = QRect();
    } else if (Config::instance()->rememberWindow() && Config::instance()->winW() > 0) {
        m_window->setGeometry(Config::instance()->winX(), Config::instance()->winY(),
                              Config::instance()->winW(), Config::instance()->winH());
    }
    m_normalGeometry = m_window->geometry();

    const auto trackGeometry = [this] {
        if (m_window && m_window->visibility() == QWindow::Windowed)
            m_normalGeometry = m_window->geometry();
    };
    connect(m_window, &QWindow::xChanged, this, trackGeometry);
    connect(m_window, &QWindow::yChanged, this, trackGeometry);
    connect(m_window, &QWindow::widthChanged, this, trackGeometry);
    connect(m_window, &QWindow::heightChanged, this, trackGeometry);

#if defined(Q_OS_MACOS)
    // 先切回 Regular 再显示：Accessory 形态下主窗口无法成为关键窗口
    MacAppLifecycle::setDockIconVisible(true);
#endif
    if (m_restoreVisibility == QWindow::Maximized)
        m_window->showMaximized();
    else if (m_restoreVisibility == QWindow::FullScreen)
        m_window->showFullScreen();
    else
        m_window->showNormal();

    m_window->raise();
    m_window->requestActivate();
#if defined(Q_OS_WIN)
    // 新建窗口同样可能经托盘/快捷键唤起：理由与上方可见分支相同
    WindowsForeground::activateWindow(m_window);
#elif defined(Q_OS_MACOS)
    MacAppLifecycle::activateApplication();
#endif
}

void App::onGlobalFontChanged()
{
    Style::instance()->applyGlobalFont();
    QTimer::singleShot(0, this, &App::reloadUi);
}

void App::reloadUi()
{
    if (!m_window || m_collapsing)
        return;

    saveWindow();
    m_pendingGeometry = m_window->geometry();
    m_restoreVisibility = m_window->visibility();

    QQuickWindow *window = m_window;
    m_window = nullptr;
    window->hide();
    window->releaseResources();
    // 等旧窗口真正销毁后再建新的，避免两棵 QML 树短暂并存
    connect(window, &QObject::destroyed, this, [this] {
        if (!m_quitting)
            QTimer::singleShot(0, this, &App::showMainWindow);
    });
    window->deleteLater();
}

void App::collapseToTray()
{
    if (!m_window || m_collapsing)
        return;

    saveWindow();
    m_restoreVisibility = m_window->visibility();

    QQuickWindow *window = m_window;
    m_window = nullptr;
    m_collapsing = true;
    window->hide();
    window->releaseResources();
    connect(window, &QObject::destroyed, this, [this] {
        m_collapsing = false;
        if (m_showPending) {
            m_showPending = false;
            QTimer::singleShot(0, this, &App::showMainWindow);
            return;
        }
        // 仅极高档保持「无浮窗即退出 UI 进程」的现状；低档驻留（热重建换速度）、
        // 高档浮窗场景由 checkAutoExitAfterFloatingClose 在浮窗全关后收尾
        if (isUiClient() && !m_quitting && !m_closingUi && !m_window && !hasOtherVisibleWindows()
            && Config::instance()->lightweightLevel() == LightweightLevel::Ultra) {
            QTimer::singleShot(0, this, [this] { exitUiToTray(); });
            return;
        }
#if defined(Q_OS_MACOS)
        // 主窗口已销毁且托盘常驻：撤掉 macOS Dock 图标与运行圆点（Accessory），
        // 菜单栏托盘成为唯一入口；桌面歌词/迷你播放器等浮窗不受影响。
        if (!m_quitting && !m_window && trayAvailable())
            MacAppLifecycle::setDockIconVisible(false);
#endif
        QTimer::singleShot(0, this, &App::trimMemory);
        QTimer::singleShot(5000, this, [this] {
            if (!m_window && !m_collapsing)
                trimMemory();
        });
        // 收起完成：按设置武装「延迟变档」计时器（档位/目标非法时内部自行取消）
        armEscalationTimer();
    });
    window->deleteLater();

    // 与 DaemonHost 的 AppUiClosing 路径同一策略：提示每个安装周期只弹一次（持久化
    // 标记说明见 DaemonHost::onRequestReceived）；m_trayTipShown 仅作会话内缓存。
    if (!isUiClient() && !m_trayTipShown && trayAvailable()) {
        m_trayTipShown = true;
        if (!AppSettings::get<bool>(QStringLiteral("App"), "trayTipShown", false)) {
            AppSettings::setValue(QStringLiteral("App"), QStringLiteral("trayTipShown"), true);
            AppSettings::sync();
            showTrayMessage(QStringLiteral("QueMusic"),
                            QStringLiteral("已最小化到系统托盘，点击托盘图标可恢复"));
        }
    }
}

// ---------------------------------------------------------------------------
// 「轻量程度」四档与延迟变档

// 「无」档：仅隐藏主窗口。QML 树与 GPU 资源原地保留，重开走 showMainWindow 的
// 可见分支（showNormal）瞬时恢复；m_window 保持非空，浮窗自动退出逻辑亦不会误触发。
void App::hideMainWindow()
{
    if (!m_window || m_collapsing)
        return;

    saveWindow();
    m_window->hide();
#if defined(Q_OS_MACOS)
    // 与其余档位统一：窗口不在就撤掉 Dock 图标与运行圆点（Accessory）
    if (trayAvailable())
        MacAppLifecycle::setDockIconVisible(false);
#endif
    armEscalationTimer();
}

// 预热替补待命（--ui-prewarm）：进程已完成 IPC 握手与快照水合但不建主窗口，
// 撤掉 macOS Dock 图标进入无窗口待命；被唤起走 AppRaise → showMainWindow（建窗口
// 时切回 Regular）。若延迟变档配置有效（目标只可能是极高），到期后静默自退且
// respawn=false，daemon 不再替补，进程链到此终止。
void App::enterPrewarmIdle()
{
#if defined(Q_OS_MACOS)
    MacAppLifecycle::setDockIconVisible(false);
#endif
    qInfo() << "[App][生命周期] 预热替补就绪（无主窗口待命）";
    armEscalationTimer();
}

// 变档目标有效性判定：变档关闭 / 目标未严格大于当前档位（设置可能在驻留期间被改）
// 时返回 -1。单进程宿主不能退出，高/极高档钳制为低（仅销毁窗口驻留）。
int App::effectiveEscalationTarget() const
{
    const Config *config = Config::instance();
    if (!config || !config->escalationEnabled())
        return -1;
    int target = config->escalationTargetLevel();
    if (!isUiClient())
        target = qMin(target, static_cast<int>(LightweightLevel::Low));
    if (target <= config->lightweightLevel())
        return -1;
    return target;
}

void App::armEscalationTimer()
{
    if (effectiveEscalationTarget() < 0 || m_quitting || m_closingUi || m_collapsing) {
        m_escalationTimer.stop();
        return;
    }
    // 主窗口仍可见（含最小化）时不武装；「无」档的隐藏窗口视为已收起
    if (m_window && m_window->isVisible()) {
        m_escalationTimer.stop();
        return;
    }
    m_escalationTimer.start(qMax(1, Config::instance()->escalationDelaySec()) * 1000);
}

void App::onEscalationTimerFired()
{
    if (m_quitting || m_closingUi || m_collapsing)
        return;
    const int target = effectiveEscalationTarget();
    if (target < 0)
        return;

    qInfo() << "[App][生命周期] 延迟变档触发: 档位" << Config::instance()->lightweightLevel()
            << "->" << target;

    if (target == LightweightLevel::Low) {
        // 无 → 低：销毁 QML 树、进程驻留（多进程与单进程同路径）
        QTimer::singleShot(0, this, &App::collapseToTray);
        return;
    }
    // 高 / 极高：退出 UI 进程（daemon 按当前档位决定是否拉预热替补）。
    // 单进程已在 effectiveEscalationTarget 钳制为低，不会走到这里。
    if (hasOtherVisibleWindows()) {
        // MV 窗等浮窗还开着：推迟到浮窗全部关闭后再退出
        watchFloatingWindowsForAutoExit();
        return;
    }
    QTimer::singleShot(0, this, [this] { exitUiToTray(); });
}

void App::quit()
{
    if (m_quitting)
        return;
    m_quitting = true;
    QMetaObject::invokeMethod(this, [this] { finalizeQuit(); }, Qt::QueuedConnection);
}

void App::finalizeQuit()
{
    if (isUiClient()) {
        saveWindow();
        if (m_window) {
            QQuickWindow *window = m_window;
            m_window = nullptr;
            window->hide();
            window->releaseResources();
            window->deleteLater();
        }
        if (IpcClient::instance()->isConnected()) {
            IpcClient::instance()->call(IpcMethod::AppQuitAll, {}, 800);
            IpcClient::instance()->disconnectFromServer();
        }
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        armUiExitSafetyNet();
        QCoreApplication::exit(0);
#if defined(Q_OS_MACOS)
        MacAppLifecycle::wakeEventLoop();
#endif
        return;
    }

    saveWindow();
    saveLastSong();

    if (m_window) {
        QQuickWindow *window = m_window;
        m_window = nullptr;
        window->hide();
        window->releaseResources();
        window->deleteLater();
    }

    if (Playback *playback = Playback::create(nullptr, nullptr)) {
        if (AudioEngine *engine = playback->player())
            engine->stop();
        playback->saveQueue();
        playback->flush();
    }

    if (m_media)
        m_media->shutdown();
    if (m_tray)
        m_tray->hide();
    if (auto *desktopWidgets = DesktopWidgetsController::instance())
        desktopWidgets->shutdownAll();

    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QCoreApplication::quit();
}

void App::initTray()
{
    if (isUiClient())
        return;

    m_tray = new SystemTrayManager(this);
    connect(m_tray, &SystemTrayManager::showWindowRequested, this, &App::showMainWindow);
    connect(m_tray, &SystemTrayManager::quitRequested, this, &App::quit);

    Playback *playback = Playback::create(nullptr, nullptr);
    if (!playback)
        return;

    connect(m_tray, &SystemTrayManager::playPauseRequested, playback, &Playback::togglePlay);
    connect(m_tray, &SystemTrayManager::previousRequested, playback, &Playback::previous);
    connect(m_tray, &SystemTrayManager::nextRequested, playback,
            [playback] { playback->next(false); });

    const auto updateTray = [this, playback] {
        const bool hasTrack = !playback->musicHash().isEmpty();
        m_tray->setNowPlaying(hasTrack ? playback->musicTitle() : QString(),
                              hasTrack ? playback->musicArtist() : QString());
        m_tray->setPlaying(playback->inplay());
    };
    connect(playback, &Playback::musicTitleChanged, this, updateTray);
    connect(playback, &Playback::musicArtistChanged, this, updateTray);
    connect(playback, &Playback::musicHashChanged, this, updateTray);
    connect(playback, &Playback::inplayChanged, this, updateTray);
    updateTray();
}

bool App::trayAvailable() const
{
    if (isUiClient())
        return m_remoteTrayAvailable;
    return m_tray && m_tray->available();
}

void App::showTrayMessage(const QString &title, const QString &body)
{
    if (m_tray)
        m_tray->showMessage(title, body);
}

void App::saveWindow()
{
    Config *config = Config::instance();
    if (!m_window || !config->rememberWindow() || m_normalGeometry.width() <= 0)
        return;

    config->set_winX(m_normalGeometry.x());
    config->set_winY(m_normalGeometry.y());
    config->set_winW(m_normalGeometry.width());
    config->set_winH(m_normalGeometry.height());
}

void App::trimMemory()
{
    m_engine->collectGarbage();
    m_engine->trimComponentCache();
    m_engine->collectGarbage();
}

void App::saveLastSong()
{
    Playback *playback = Playback::create(nullptr, nullptr);
    if (!playback || playback->musicHash().isEmpty())
        return;

    Config *config = Config::instance();
    config->set_lastSongName(playback->musicTitle());
    config->set_lastSongArtist(playback->musicArtist());
    config->set_lastSongCover(playback->player()->urlStr());
    config->set_lastSongHash(playback->musicHash());
    config->set_lastSongSource(playback->musicSource());
}

void App::playStartupFile()
{
    const QStringList args = QCoreApplication::arguments();
    QString file;
    for (int i = 1; i < args.size(); ++i) {
        const QString arg = args.at(i).trimmed();
        if (arg.isEmpty() || arg.startsWith(QLatin1Char('-')))
            continue;
        const QString suffix = QFileInfo(arg).suffix().toLower();
        if (audioExtensions().contains(suffix)) {
            file = arg;
            break;
        }
    }
    if (file.isEmpty())
        return;

    const QString name = QUrl::fromPercentEncoding(QFileInfo(file).fileName().toUtf8());
    Playback *playback = Playback::create(nullptr, nullptr);
    if (playback)
        playback->playLocalSong(file, name);
}
