// SPDX-License-Identifier: MIT
// Keep desktop rubber-band selection alive when the pointer crosses a window
// on Treeland: while selecting, show transparent full-screen layer-shell
// overlay windows so pointer motion/release stays in the desktop process, and
// reparent the rubber band onto the overlay so it draws above other windows.
//
// Treeland breaks the Wayland implicit grab when a new surface maps mid-drag
// (a tooltip or notification popping up), so the button release may be
// delivered to another client and the selection stays stuck. As a safety net
// a persistent `treeland-debug events` watcher (run through passwordless sudo
// so it can attach to the compositor's debug socket owned by the `dde` user)
// ends the selection whenever the compositor reports any pointer release.

#include <QCoreApplication>
#include <QDateTime>
#include <QEvent>
#include <QFileInfo>
#include <QGuiApplication>
#include <QHash>
#include <QList>
#include <QMetaObject>
#include <QMouseEvent>
#include <QObject>
#include <QPoint>
#include <QPointer>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRect>
#include <QScreen>
#include <QString>
#include <QTime>
#include <QWidget>
#include <QWindow>
#include <QtGlobal>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <csignal>
#include <ctime>
#include <dlfcn.h>
#include <sys/types.h>
#include <unistd.h>
#include <wayland-client.h>

namespace {

const char *kCanvasLib =
    "/usr/lib/x86_64-linux-gnu/dde-file-manager/plugins/desktop-core/libdd-canvas-plugin.so";
const char *kShellLib = "/usr/lib/x86_64-linux-gnu/libdde-shell.so.1";

void (*real_beginSelect)(void *, const QPoint *, bool) = nullptr;
void (*real_endSelect)(void *) = nullptr;
void (*real_setEnd)(void *, const QPoint *) = nullptr;
void (*real_rubberTouch)(void *, QWidget *) = nullptr;

void *g_boxSelector = nullptr;
bool g_finishing = false;

void *(*layer_get)(QWindow *) = nullptr;
void (*layer_setScope)(void *, const QString *) = nullptr;
void (*layer_setAnchors)(void *, unsigned) = nullptr;
void (*layer_setExclusiveZone)(void *, int) = nullptr;
void (*layer_setKeyboardInteractivity)(void *, int) = nullptr;
void (*layer_setScreenConfiguration)(void *, int) = nullptr;
void (*layer_setLayer)(void *, int) = nullptr;

QList<QPointer<QWidget>> g_catchers; // persistent overlays, one per screen
QHash<QScreen *, QPointer<QWidget>> g_screenCatchers;
QPointer<QWidget> g_catcher; // overlay on the screen where selection began
bool g_active = false;
bool g_initialized = false;

wl_surface *g_lastSurface = nullptr;

struct PointerHook
{
    wl_pointer *pointer = nullptr;
    wl_pointer_listener original {};
    wl_pointer_listener wrapped {};
    void *data = nullptr;
};

PointerHook *g_pointer_hook = nullptr;

QProcess *g_eventsProc = nullptr;
bool g_eventsTriedPlain = false;
qint64 g_eventsStartEpoch = 0;

class CatcherFilter : public QObject
{
public:
    bool eventFilter(QObject *watched, QEvent *event) override;
};
CatcherFilter *g_filter = nullptr;

void dbg(const char *fmt, ...)
{
    static const bool enabled = [] {
        const char *v = std::getenv("DDE_BOXSELECT_DEBUG");
        return v && *v && std::strcmp(v, "0") != 0;
    }();
    if (!enabled)
        return;
    static const char *path = [] {
        const char *v = std::getenv("DDE_BOXSELECT_LOG");
        return (v && *v) ? v : "/tmp/dde-boxselect.log";
    }();
    va_list ap;
    va_start(ap, fmt);
    FILE *f = std::fopen(path, "a");
    if (f) {
        std::fprintf(f, "[dde-boxselect %ld] ", static_cast<long>(std::time(nullptr)));
        std::vfprintf(f, fmt, ap);
        std::fprintf(f, "\n");
        std::fclose(f);
    }
    va_end(ap);
}

void *resolveSymbol(const char *symbol, const char *library)
{
    void *handle = dlopen(library, RTLD_NOLOAD | RTLD_LAZY);
    if (handle) {
        if (void *p = dlsym(handle, symbol))
            return p;
    }
    if (void *p = dlsym(RTLD_NEXT, symbol))
        return p;
    handle = dlopen(library, RTLD_LAZY | RTLD_LOCAL);
    if (handle) {
        if (void *p = dlsym(handle, symbol))
            return p;
    }
    return nullptr;
}

void initOnce()
{
    if (g_initialized)
        return;
    g_initialized = true;

    real_beginSelect = reinterpret_cast<void (*)(void *, const QPoint *, bool)>(
        resolveSymbol("_ZN15ddplugin_canvas11BoxSelector11beginSelectERK6QPointb", kCanvasLib));
    real_endSelect = reinterpret_cast<void (*)(void *)>(
        resolveSymbol("_ZN15ddplugin_canvas11BoxSelector9endSelectEv", kCanvasLib));
    real_setEnd = reinterpret_cast<void (*)(void *, const QPoint *)>(
        resolveSymbol("_ZN15ddplugin_canvas11BoxSelector6setEndERK6QPoint", kCanvasLib));
    real_rubberTouch = reinterpret_cast<void (*)(void *, QWidget *)>(
        resolveSymbol("_ZN15ddplugin_canvas10RubberBand5touchEP7QWidget", kCanvasLib));

    layer_get = reinterpret_cast<void *(*)(QWindow *)>(
        resolveSymbol("_ZN2ds17DLayerShellWindow3getEP7QWindow", kShellLib));
    layer_setScope = reinterpret_cast<void (*)(void *, const QString *)>(
        resolveSymbol("_ZN2ds17DLayerShellWindow8setScopeERK7QString", kShellLib));
    layer_setAnchors = reinterpret_cast<void (*)(void *, unsigned)>(
        resolveSymbol("_ZN2ds17DLayerShellWindow10setAnchorsE6QFlagsINS0_6AnchorEE", kShellLib));
    layer_setExclusiveZone = reinterpret_cast<void (*)(void *, int)>(
        resolveSymbol("_ZN2ds17DLayerShellWindow16setExclusiveZoneEi", kShellLib));
    layer_setKeyboardInteractivity = reinterpret_cast<void (*)(void *, int)>(
        resolveSymbol("_ZN2ds17DLayerShellWindow24setKeyboardInteractivityENS0_21KeyboardInteractivityE", kShellLib));
    layer_setScreenConfiguration = reinterpret_cast<void (*)(void *, int)>(
        resolveSymbol("_ZN2ds17DLayerShellWindow22setScreenConfigurationENS0_19ScreenConfigurationE", kShellLib));
    layer_setLayer = reinterpret_cast<void (*)(void *, int)>(
        resolveSymbol("_ZN2ds17DLayerShellWindow8setLayerENS0_5LayerE", kShellLib));

    dbg("init real_begin=%p real_end=%p real_setEnd=%p rubberTouch=%p layer_get=%p",
        reinterpret_cast<void *>(real_beginSelect), reinterpret_cast<void *>(real_endSelect),
        reinterpret_cast<void *>(real_setEnd), reinterpret_cast<void *>(real_rubberTouch),
        reinterpret_cast<void *>(layer_get));
}

void hideCatchers()
{
    for (const QPointer<QWidget> &c : g_catchers) {
        if (c && c->isVisible()) {
            dbg("hide catcher %p", c.data());
            c->hide();
        }
    }
    g_catcher.clear();
    g_active = false;
}

void stopEventsWatcher()
{
    if (g_eventsProc && g_eventsProc->state() != QProcess::NotRunning) {
        const qint64 pid = g_eventsProc->processId();
        dbg("events watcher stopped (pgid=%lld)", static_cast<long long>(pid));
        // Kill the whole process group: sudo keeps its child (treeland-debug)
        // in our group, and killing sudo alone would orphan the child.
        ::kill(-static_cast<pid_t>(pid), SIGKILL);
        g_eventsProc->kill();
        g_eventsProc->waitForFinished(300);
    }
}

void finishSelection(void *self, const char *why)
{
    if (g_finishing)
        return;
    g_finishing = true;
    g_boxSelector = self;
    dbg("finish why=%s", why);
    hideCatchers();
    stopEventsWatcher();
    if (real_endSelect && self)
        real_endSelect(self);
    g_boxSelector = nullptr;
    g_finishing = false;
}

bool CatcherFilter::eventFilter(QObject *watched, QEvent *event)
{
    Q_UNUSED(watched);
    if (!g_active)
        return false;

    if (event->type() == QEvent::MouseMove) {
        auto *me = static_cast<QMouseEvent *>(event);
        // The overlay never got the press, so Qt reports buttons=0 for its
        // moves. Feed the position into BoxSelector ourselves and swallow the
        // event so BoxSelector's filter does not treat it as a release.
        if (g_boxSelector && real_setEnd) {
            QPoint gp = me->globalPosition().toPoint();
            real_setEnd(g_boxSelector, &gp);
        }
        return true;
    }

    if (event->type() == QEvent::MouseButtonRelease) {
        finishSelection(g_boxSelector, "qt-filter");
        return false;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Compositor-level release watcher: `treeland-debug events` prints one line
// per input event, e.g. "HH:MM:SS.mmm  button                 button 1 release @x,y -> id".
// The stream is fed by the compositor itself, so it keeps working even when
// pointer focus has been stolen away from dde-shell by a newly mapped window.
// ---------------------------------------------------------------------------

qint64 g_eventsStartMsec = 0; // ms since midnight when the watcher process started

// "HH:MM:SS.mmm" -> ms since midnight, or -1 if the prefix does not parse.
qint64 lineTimestampMsec(const QByteArray &line)
{
    if (line.size() < 12)
        return -1;
    const char *s = line.constData();
    if (!(s[2] == ':' && s[5] == ':' && s[8] == '.'))
        return -1;
    auto two = [](const char *p) { return (p[0] - '0') * 10 + (p[1] - '0'); };
    const int h = two(s), m = two(s + 3), sec = two(s + 6), ms = (s[9] - '0') * 100 + (s[10] - '0') * 10 + (s[11] - '0');
    if (h < 0 || h > 23 || m < 0 || m > 59 || sec < 0 || sec > 59)
        return -1;
    return (static_cast<qint64>(h) * 3600 + m * 60 + sec) * 1000 + ms;
}

void onEventsStdout()
{
    if (!g_eventsProc)
        return;
    static unsigned lines = 0;
    while (g_eventsProc->canReadLine()) {
        const QByteArray line = g_eventsProc->readLine();
        if (++lines <= 5 || (lines % 500) == 0)
            dbg("events watcher line #%u: %s", lines, line.trimmed().constData());
        if (!(line.contains("button") && line.contains("release")))
            continue;
        // The debug server replays recent events to a new subscriber; only
        // act on lines stamped after the watcher itself started.
        if (g_eventsStartMsec > 0) {
            const qint64 t = lineTimestampMsec(line);
            if (t < 0 || t < g_eventsStartMsec)
                continue;
        }
        if (g_active && !g_finishing && QCoreApplication::instance()) {
            void *self = g_boxSelector;
            dbg("compositor release seen: %s", line.trimmed().constData());
            QMetaObject::invokeMethod(QCoreApplication::instance(), [self]() {
                if (g_active && !g_finishing)
                    finishSelection(self, "compositor-release");
            }, Qt::QueuedConnection);
        }
    }
}

QString debugSocketUrl()
{
    // The sandbox/test compositor keeps its debug socket inside
    // $XDG_RUNTIME_DIR; the live compositor (running as the `dde` user) keeps
    // it in /run/treeland-debug, which treeland-debug probes by default.
    const QByteArray rt = qgetenv("XDG_RUNTIME_DIR");
    if (!rt.isEmpty()) {
        const QString path = QString::fromLocal8Bit(rt) + QStringLiteral("/org.deepin.dde.treeland.debug");
        if (QFileInfo(path).exists())
            return QStringLiteral("local:") + path;
    }
    return QString();
}

void startEventsWatcher()
{
    if (g_eventsProc && g_eventsProc->state() != QProcess::NotRunning)
        return;
    if (!g_eventsProc) {
        g_eventsProc = new QProcess;
        g_eventsProc->setProcessChannelMode(QProcess::SeparateChannels);
        g_eventsProc->setChildProcessModifier([]() { setpgid(0, 0); });
        QObject::connect(g_eventsProc, &QProcess::readyReadStandardOutput, onEventsStdout);
        QObject::connect(g_eventsProc, &QProcess::readyReadStandardError, g_eventsProc, []() {
            if (!g_eventsProc)
                return;
            const QByteArray chunk = g_eventsProc->readAllStandardError();
            dbg("events watcher stderr: %s", chunk.trimmed().constData());
        });
        QObject::connect(g_eventsProc, &QProcess::finished, g_eventsProc, [](int code, QProcess::ExitStatus status) {
            dbg("events watcher exited code=%d status=%d", code, static_cast<int>(status));
            // `sudo -n` fails fast when it may not run without a password;
            // retry once without sudo (works when the debug socket is
            // user-accessible or polkit authorization is cached).
            if (!g_eventsTriedPlain && status == QProcess::NormalExit && code != 0
                && QDateTime::currentMSecsSinceEpoch() - g_eventsStartEpoch < 3000
                && QCoreApplication::instance()) {
                g_eventsTriedPlain = true;
                dbg("events watcher: sudo path failed, retrying without sudo");
                QMetaObject::invokeMethod(QCoreApplication::instance(), []() {
                    startEventsWatcher();
                }, Qt::QueuedConnection);
            }
        });
        QObject::connect(g_eventsProc, &QProcess::errorOccurred, g_eventsProc, [](QProcess::ProcessError err) {
            dbg("events watcher error=%d", static_cast<int>(err));
        });
    }

    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.remove(QStringLiteral("LD_PRELOAD")); // never preload our shim into the watcher
    env.remove(QStringLiteral("LC_ALL"));
    // treeland-debug hangs during startup under the C/POSIX locale; make sure
    // the child gets a UTF-8 locale even if the desktop process has none.
    const QString lang = env.value(QStringLiteral("LANG"));
    if (lang.isEmpty() || lang == QLatin1String("C") || lang == QLatin1String("POSIX"))
        env.insert(QStringLiteral("LANG"), QStringLiteral("C.UTF-8"));

    QStringList args;
    QString program;
    const QString helper = QStringLiteral("/usr/local/lib/dde-boxselect/watcher-helper");
    const QString tdbg = QStringLiteral("/usr/bin/treeland-debug");
    const QString stdbuf = QStringLiteral("/usr/bin/stdbuf");
    if (!g_eventsTriedPlain) {
        // Passwordless sudo lets us attach to the live compositor's debug
        // socket (owned by the `dde` user) without any polkit prompt. The
        // watcher runs through watcher-helper, which kills it when sudo dies.
        program = QStringLiteral("/usr/bin/sudo");
        args << QStringLiteral("-n") << helper << stdbuf << QStringLiteral("-oL")
             << tdbg << QStringLiteral("--no-escalate")
             << QStringLiteral("--connect-timeout-ms") << QStringLiteral("3000");
    } else {
        program = helper;
        args << stdbuf << QStringLiteral("-oL") << tdbg
             << QStringLiteral("--connect-timeout-ms") << QStringLiteral("3000");
    }
    const QString url = debugSocketUrl();
    if (!url.isEmpty())
        args << QStringLiteral("--url") << url;
    args << QStringLiteral("events") << QStringLiteral("50");

    g_eventsProc->setProcessEnvironment(env);
    g_eventsStartMsec = QTime::currentTime().msecsSinceStartOfDay();
    g_eventsStartEpoch = QDateTime::currentMSecsSinceEpoch();
    g_eventsProc->start(program, args);
    if (g_eventsProc->waitForStarted(300)) {
        dbg("events watcher started: %s %s", program.toUtf8().constData(),
            args.join(QLatin1Char(' ')).toUtf8().constData());
    } else {
        dbg("events watcher failed to start");
    }
}

// ---------------------------------------------------------------------------
// Catcher overlays
// ---------------------------------------------------------------------------

static QWidget *keeperWidget()
{
    static QWidget *k = new QWidget;
    return k;
}

QWidget *createCatcherForScreen(QScreen *screen)
{
    auto *w = new QWidget(nullptr);
    w->setWindowFlags(Qt::FramelessWindowHint);
    w->setAttribute(Qt::WA_NativeWindow);
    w->setAttribute(Qt::WA_TranslucentBackground);
    w->setAttribute(Qt::WA_NoSystemBackground);
    w->setAttribute(Qt::WA_ShowWithoutActivating);
    w->setAutoFillBackground(false);
    w->setFocusPolicy(Qt::NoFocus);
    g_lastSurface = nullptr;
    w->winId();

    QWindow *win = w->windowHandle();
    if (win && screen)
        win->setScreen(screen);

    if (win && layer_get) {
        void *layer = layer_get(win);
        if (layer) {
            QString scope(QStringLiteral("dde-boxselect/catcher"));
            if (layer_setScope)
                layer_setScope(layer, &scope);
            if (layer_setAnchors)
                layer_setAnchors(layer, 15 /* Top|Bottom|Left|Right */);
            if (layer_setExclusiveZone)
                layer_setExclusiveZone(layer, -1);
            if (layer_setKeyboardInteractivity)
                layer_setKeyboardInteractivity(layer, 0);
            if (layer_setScreenConfiguration)
                layer_setScreenConfiguration(layer, 0);
            if (layer_setLayer)
                layer_setLayer(layer, 3 /* LayerOverlay */);
            dbg("catcher %p screen=%s layer=%p layer=Overlay", w,
                screen ? screen->name().toUtf8().constData() : "(null)", layer);
        } else {
            dbg("catcher %p: no DLayerShellWindow", w);
        }
    } else {
        dbg("catcher %p: no window handle/layer_get", w);
    }

    if (screen)
        w->setGeometry(screen->geometry());
    w->show();
    dbg("catcher shown geometry=%dx%d+%d+%d screen=%s surface=%p", w->width(), w->height(),
        w->x(), w->y(), screen ? screen->name().toUtf8().constData() : "(null)",
        static_cast<void *>(g_lastSurface));
    return w;
}

void createCatchers(QScreen *beginScreen)
{
    const QList<QScreen *> screens = QGuiApplication::screens();
    if (!beginScreen)
        beginScreen = QGuiApplication::primaryScreen();

    g_catcher.clear();
    for (QScreen *screen : screens) {
        QPointer<QWidget> w = g_screenCatchers.value(screen);
        if (!w) {
            w = createCatcherForScreen(screen);
            g_screenCatchers.insert(screen, w);
            g_catchers.append(w);
        }
        if (screen == beginScreen)
            g_catcher = w;
    }
    if (!g_catcher && !g_catchers.isEmpty())
        g_catcher = g_screenCatchers.value(screens.first(), g_catchers.first());
    for (const QPointer<QWidget> &c : g_catchers) {
        if (c && !c->isVisible()) {
            dbg("show catcher %p", c.data());
            c->show();
        }
    }
    g_active = true;
}

} // namespace

extern "C" void hook_beginSelect(void *, const QPoint *, bool)
    __asm__("_ZN15ddplugin_canvas11BoxSelector11beginSelectERK6QPointb");
extern "C" void hook_beginSelect(void *self, const QPoint *globalPos, bool autoSelect)
{
    initOnce();
    QScreen *screen = globalPos ? QGuiApplication::screenAt(*globalPos) : nullptr;
    QRect sg = screen ? screen->geometry() : QRect();
    dbg("beginSelect pos=(%d,%d) screen=%s geom=(%d,%d %dx%d) dpr=%.2f",
        globalPos ? globalPos->x() : -1, globalPos ? globalPos->y() : -1,
        screen ? screen->name().toUtf8().constData() : "(null)",
        sg.x(), sg.y(), sg.width(), sg.height(), screen ? screen->devicePixelRatio() : 0.0);
    g_boxSelector = self;
    if (!g_filter)
        g_filter = new CatcherFilter;
    if (QCoreApplication::instance())
        QCoreApplication::instance()->installEventFilter(g_filter);
    startEventsWatcher();
    if (real_beginSelect)
        real_beginSelect(self, globalPos, autoSelect);
    createCatchers(screen);
}

extern "C" void hook_endSelect(void *) __asm__("_ZN15ddplugin_canvas11BoxSelector9endSelectEv");
extern "C" void hook_endSelect(void *self)
{
    initOnce();
    dbg("endSelect hook");
    finishSelection(self, "endSelect");
}

extern "C" void hook_rubberTouch(void *, QWidget *)
    __asm__("_ZN15ddplugin_canvas10RubberBand5touchEP7QWidget");
extern "C" void hook_rubberTouch(void *self, QWidget *parent)
{
    initOnce();
    if (g_active && g_catcher && parent != g_catcher.data()) {
        if (real_rubberTouch)
            real_rubberTouch(self, g_catcher.data());
        return;
    }
    if (parent != keeperWidget()) {
        // Never leave the band painted on the desktop canvas: repaint the
        // revealed area and park the band on a hidden keeper widget.
        if (parent)
            parent->update();
        if (real_rubberTouch)
            real_rubberTouch(self, keeperWidget());
        return;
    }
    if (real_rubberTouch)
        real_rubberTouch(self, parent);
}

namespace {

typedef int (*WlAddListenerFn)(wl_proxy *, void (**)(void), void *);
WlAddListenerFn real_wl_proxy_add_listener = nullptr;

PointerHook *findPointerHook(wl_pointer *pointer)
{
    if (g_pointer_hook && g_pointer_hook->pointer == pointer)
        return g_pointer_hook;
    return nullptr;
}

static void pointer_motion(void *data, wl_pointer *pointer, uint32_t time,
                           wl_fixed_t sx, wl_fixed_t sy)
{
    PointerHook *hook = findPointerHook(pointer);
    static unsigned counter = 0;
    if (hook && g_active && (++counter % 100) == 0)
        dbg("wl_pointer motion #%u x=%.1f y=%.1f", counter,
            wl_fixed_to_double(sx), wl_fixed_to_double(sy));
    if (hook && hook->original.motion)
        hook->original.motion(data, pointer, time, sx, sy);
}

static void pointer_button(void *data, wl_pointer *pointer, uint32_t serial, uint32_t time,
                           uint32_t button, uint32_t state)
{
    PointerHook *hook = findPointerHook(pointer);
    if (hook) {
        dbg("wl_pointer button btn=0x%x state=%u serial=%u active=%d",
            button, state, serial, g_active ? 1 : 0);
        if (state == WL_POINTER_BUTTON_STATE_RELEASED && button == 0x110 && g_active) {
            void *self = g_boxSelector;
            dbg("wl_pointer button release -> finish");
            if (self && QCoreApplication::instance()) {
                QMetaObject::invokeMethod(QCoreApplication::instance(), [self]() {
                    if (g_active)
                        finishSelection(self, "wl-pointer");
                }, Qt::QueuedConnection);
            }
        }
    }
    // Always forward the event, even for pointer objects we did not wrap
    // (several wl_pointer proxies may exist in one process).
    if (hook && hook->original.button)
        hook->original.button(data, pointer, serial, time, button, state);
}

} // namespace

extern "C" int wl_proxy_add_listener(wl_proxy *proxy, void (**implementation)(void), void *data)
{
    if (!real_wl_proxy_add_listener)
        real_wl_proxy_add_listener = reinterpret_cast<WlAddListenerFn>(dlsym(RTLD_NEXT, "wl_proxy_add_listener"));

    if (proxy && wl_proxy_get_class(proxy)
        && std::strcmp(wl_proxy_get_class(proxy), "wl_surface") == 0) {
        if (!g_lastSurface)
            g_lastSurface = reinterpret_cast<wl_surface *>(proxy);
    }

    if (proxy && implementation && wl_proxy_get_class(proxy)
        && std::strcmp(wl_proxy_get_class(proxy), "wl_pointer") == 0) {
        auto *hook = new PointerHook;
        hook->pointer = reinterpret_cast<wl_pointer *>(proxy);
        hook->original = *reinterpret_cast<const wl_pointer_listener *>(implementation);
        hook->wrapped = hook->original;
        hook->wrapped.button = &pointer_button;
        hook->wrapped.motion = &pointer_motion;
        hook->data = data;
        g_pointer_hook = hook;
        implementation = reinterpret_cast<void (**)(void)>(&hook->wrapped);
    }

    if (!real_wl_proxy_add_listener)
        return -1;
    return real_wl_proxy_add_listener(proxy, implementation, data);
}