// The settings file, the "Show in all apps" flow, the lock that keeps one instance running, and the
// tray that outlives the window. The programs the window starts are replaced by scripts next to this
// test, which only write down that they were called.
#define GUI_TEST
#include "../gui.cpp"
#include "check.h"

static bool waitFor(const std::function<bool()> &done, int ms = 5000)
{
    QElapsedTimer t; t.start();
    while (!done()) { if (t.elapsed() > ms) return false; QCoreApplication::processEvents(QEventLoop::AllEvents, 20); QThread::msleep(5); }
    return true;
}
static QByteArray contents(const QString &path) { QFile f(path); return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray(); }
static void write(const QString &path, const QByteArray &text, bool exec = false)
{
    QFile f(path); if (!f.open(QIODevice::WriteOnly)) qFatal("cannot write a test file");
    f.write(text); f.close();
    if (exec) f.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
}

static void testConfig(const QString &conf)
{
    write(conf, "# keep me\nPHONE_IP = 10.0.0.5\nROTATE=-90\nMIRROR=yes\nCENTER_STAGE=yes\nOTHER=1\nPORT=80\n");
    Config c; CHECK(c.load());
    CHECK(c.ip == "10.0.0.5"); CHECK(c.rotate == 270); CHECK(c.mirror); CHECK(c.center); CHECK(c.port == 4747); CHECK(!c.allApps);
    c.rotate = 90; c.allApps = true; QString err; CHECK(c.save(&err));
    const QByteArray out = contents(conf);
    CHECK(out.startsWith("# keep me\nPHONE_IP=10.0.0.5\nROTATE=90\n")); CHECK(out.contains("OTHER=1\n")); CHECK(out.contains("ALL_APPS=yes\n"));
    CHECK(out.count("\nROTATE=") == 1);
    Config again; CHECK(again.load() && again.allApps && again.rotate == 90);
}

static void testCenterStage(const QString &conf)
{
    write(conf, "PORT=4747\nFILL=yes\n");
    Window w; CHECK(!w.center->isChecked()); CHECK(w.fill->isEnabled());
    w.center->click(); CHECK(contents(conf).contains("CENTER_STAGE=yes\n")); CHECK(!w.fill->isEnabled());
    w.center->click(); CHECK(contents(conf).contains("CENTER_STAGE=no\n")); CHECK(w.fill->isEnabled());
    CHECK(contents(conf).contains("FILL=yes\n"));
    w.steady->click(); CHECK(contents(conf).contains("STABILIZE=yes\n"));
    auto can1080 = [&] { return bool(w.res->model()->flags(w.res->model()->index(w.res->findData("1080p"), 0)) & Qt::ItemIsEnabled); };
    CHECK(can1080()); w.center->click(); CHECK(!can1080());
    auto first = [&] { return w.res->itemText(1).startsWith("1920"); };       // FILL=yes: stays wide when turned
    w.right->click(); CHECK(first()); CHECK(w.fill->isEnabled()); w.fill->click(); CHECK(!first());
    w.right->click(); CHECK(first());
    w.autoRotate->click(); CHECK(contents(conf).contains("AUTO_ROTATE=yes\n")); CHECK(!w.left->isEnabled() && !w.right->isEnabled());
    w.gotStatus("phone=idle\nrotate=270\n"); CHECK(contents(conf).contains("\nROTATE=270\n"));      // what was found is kept
    w.autoRotate->click(); CHECK(w.left->isEnabled());
    w.gotStatus("phone=idle\nrotate=0\n"); CHECK(w.cfg.rotate == 270);
}

static void testAllApps(const QString &conf, const QString &calls)
{
    auto count = [&](const char *what) { return contents(calls).count(what); };
    auto popup = [](Window &w) { return w.findChild<QMessageBox *>(); };
    auto click = [](QMessageBox *m, QMessageBox::ButtonRole role) {
        for (auto *b : m->buttons()) if (m->buttonRole(b) == role) { b->click(); return; }
    };
    write(conf, "PORT=4747\n"); write(calls, "");
    Window w; w.show();
    CHECK(waitFor([&] { return count("pipewire") == 1; }));

    w.all->click();                                    // cancelled in our popup: no password prompt
    CHECK(waitFor([&] { return popup(w); })); CHECK(count("webcam") == 0);
    if (popup(w)) click(popup(w), QMessageBox::RejectRole);
    CHECK(waitFor([&] { return !popup(w); })); CHECK(!w.cfg.allApps); CHECK(count("webcam") == 0);

    w.all->click();                                    // cancelled in the password prompt: asked once, then back
    CHECK(waitFor([&] { return popup(w); }));
    if (popup(w)) click(popup(w), QMessageBox::AcceptRole);
    CHECK(waitFor([&] { return popup(w) && popup(w)->windowTitle().contains("Not shown"); }));
    if (popup(w)) { CHECK(popup(w)->text().contains("prompt was cancelled")); popup(w)->close(); }
    CHECK(!w.cfg.allApps); CHECK(contents(conf).contains("ALL_APPS=no"));
    CHECK(waitFor([&] { return count("pipewire") == 2; }));
    waitFor([] { return false; }, 1000); CHECK(count("webcam") == 1);
}

static void testInstance(const QTemporaryDir &dir)
{
    const QString path = dir.filePath("instance.sock");
    const int first = instanceLock(path);
    CHECK(first >= 0 && first != 1);                     // we hold the socket (1 would mean "already running")
    CHECK(instanceLock(path) == 1);                       // a second start is handed over
    ::close(first);
    const int again = instanceLock(path);                 // the socket of an instance that died is taken over
    CHECK(again >= 0 && again != 1);
    CHECK(instanceLock(path) == 1);                       // and it is listening
    ::close(again);
}

// The tray: with none, closing the window is the end; with one, the window goes to the tray and
// comes back from the menu or a click on the icon.
static void testTray()
{
    Window w; w.show();
    CHECK(!w.tray);                                        // no tray host here: the constructor left none
    CHECK(w.close());                                      // so closing the window closes the app
    w.show();

    w.makeTray();                                          // what the constructor does where the desktop has a tray
    CHECK(w.tray && w.tray->toolTip() == "Phone Webcam");
    CHECK(!qApp->quitOnLastWindowClosed());                // closing the window is not quitting
    auto *menu = w.tray->contextMenu();
    CHECK(menu && menu->actions().size() == 2);
    CHECK(menu->actions().at(0)->text() == "Show window");
    CHECK(menu->actions().at(1)->text() == "Quit");

    CHECK(!w.close());                                     // the window goes to the tray instead
    CHECK(w.isHidden());
    menu->actions().at(0)->trigger();                      // "Show window" brings it back
    CHECK(w.isVisible());
    w.tray->activated(QSystemTrayIcon::Trigger);           // a click on the icon hides what is showing
    CHECK(w.isHidden());
    w.tray->activated(QSystemTrayIcon::Trigger);           // and brings it back
    CHECK(w.isVisible());
    w.tray->activated(QSystemTrayIcon::Context);           // a right-click is not a click
    CHECK(w.isVisible());
}

int main(int argc, char **argv)
{
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);
    QTemporaryDir dir; const QString conf = dir.filePath("conf"), calls = dir.filePath("calls"), bin = app.applicationDirPath();
    qputenv("DROIDCAM_UVC_CONF", QFile::encodeName(conf)); qputenv("DROIDCAM_UVC_SOCK", QFile::encodeName(dir.filePath("run/control.sock")));
    qputenv("CALLS", QFile::encodeName(calls));
    write(bin + "/droidcam-pipewire", "#!/bin/sh\necho pipewire >> \"$CALLS\"\nexec sleep 30\n", true);
    write(bin + "/droidcam-uvc", "#!/bin/sh\necho webcam >> \"$CALLS\"\necho 'The password prompt was cancelled.' >&2\nexit 1\n", true);
    write(bin + "/droidcam-uvc.conf", "PORT=4747\n");

    prepareStandalone();
    CHECK(QFile::exists(conf)); CHECK(!(QFile::permissions(conf) & (QFile::ReadGroup | QFile::ReadOther)));
    testConfig(conf); testCenterStage(conf); testAllApps(conf, calls); testInstance(dir); testTray();
    return finish("gui");
}
