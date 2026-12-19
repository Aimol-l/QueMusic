#pragma once

#include <QCborMap>
#include <QClipboard>
#include <QGuiApplication>
#include <QObject>
#include <QPointer>
#include <QRect>
#include <QSet>
#include <QString>
#include <QTimer>
#include <QWindow>
#include <QtQmlIntegration/qqmlintegration.h>

class QQmlComponent;
class QQmlEngine;
class QJSEngine;
class QQuickWindow;
class GlobalShortcutManager;
class MediaSession;
class SystemTrayManager;

class App final : public QObject
{
    Q_OBJECT
    QML_NAMED_ELEMENT(App)
    QML_SINGLETON
    Q_PROPERTY(bool mediaControlsAvailable READ mediaControlsAvailable NOTIFY mediaControlsAvailableChanged FINAL)
    Q_PROPERTY(bool mediaControlsEnabled READ mediaControlsEnabled WRITE setMediaControlsEnabled NOTIFY mediaControlsEnabledChanged FINAL)
    Q_PROPERTY(QString mediaControlsName READ mediaControlsName NOTIFY mediaControlsNameChanged FINAL)
    Q_PROPERTY(QString qtVersion READ qtVersion CONSTANT FINAL)

public:
    static App *create(QQmlEngine *engine, QJSEngine *);
    static App *instance();

    void applyHelloPayload(const QCborMap &payload);

    bool mediaControlsAvailable() const;
    bool mediaControlsEnabled() const;
    void setMediaControlsEnabled(bool on);
    QString mediaControlsName() const;
    QString qtVersion() const { return QString::fromLatin1(qVersion()); }

    Q_INVOKABLE void requestClose();
    Q_INVOKABLE void showMainWindow();
    Q_INVOKABLE void quit();

    // 预热替补待命（--ui-prewarm 启动的 UI 进程）：不建主窗口、撤 Dock 图标，
    // 按配置武装延迟变档计时器；被唤起走 AppRaise → showMainWindow
    void enterPrewarmIdle();

    // 字体只影响之后创建的 QML Text，换字体后重建主窗口让界面用上新字体
    Q_INVOKABLE void reloadUi();

signals:
    void mediaControlsAvailableChanged();
    void mediaControlsEnabledChanged();
    void mediaControlsNameChanged();

private:
    explicit App(QQmlEngine *engine);
    ~App() override;

    void onIpcEvent(const QString &event, const QCborMap &payload);
    void applyRemoteMediaControls(const QCborMap &payload);
    void toggleMainWindow();
    bool hasOtherVisibleWindows() const;
    void watchFloatingWindowsForAutoExit();
    void checkAutoExitAfterFloatingClose();
    // respawn=false：预热替补延迟自退用，daemon 不得再次拉起替补（防进程无限换血）
    void exitUiToTray(bool respawn = true);
    void collapseToTray();
    // 「无」档：仅隐藏主窗口，QML 树原地保留，重开瞬时
    void hideMainWindow();
    // 延迟变档计时器：仅在主窗口已收起且目标档位严格大于当前档位时武装；
    // 窗口恢复显示即取消。设置变更经 Config 信号走到 armEscalationTimer 重新评估
    int effectiveEscalationTarget() const;
    void armEscalationTimer();
    void onEscalationTimerFired();
    // UI 进程退出兜底：撤 Dock 图标 + 外部看门狗强杀（详见 App.cpp 实现注释）
    void armUiExitSafetyNet();
    void onGlobalFontChanged();
    void initTray();
    void finalizeQuit();
    bool trayAvailable() const;
    void showTrayMessage(const QString &title, const QString &body);
    void saveWindow();
    void trimMemory();
    void saveLastSong();
    void playStartupFile();

    QQmlEngine *m_engine;
    QQmlComponent *m_component;
    QPointer<QQuickWindow> m_window;
    SystemTrayManager *m_tray = nullptr;
    MediaSession *m_media = nullptr;
    GlobalShortcutManager *m_hotkeys = nullptr;
    QWindow::Visibility m_restoreVisibility = QWindow::Windowed;
    QRect m_normalGeometry;
    QRect m_pendingGeometry;
    bool m_collapsing = false;
    bool m_quitting = false;
    bool m_closingUi = false;
    bool m_showPending = false;
    bool m_trayTipShown = false;
    QTimer m_escalationTimer;   // 单发：关窗驻留后延迟升级到更轻档位

    bool m_remoteTrayAvailable = true;
    bool m_remoteMediaAvailable = false;
    bool m_remoteMediaEnabled = false;
    QString m_remoteMediaName;
    QSet<QObject *> m_watchedFloatingWindows;

public slots:
    void copyText(const QString &text) {
        QGuiApplication::clipboard()->setText(text);
    }
    QString pasteText() {
        return QGuiApplication::clipboard()->text();
    }
};
