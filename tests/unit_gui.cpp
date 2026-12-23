// The settings file and the "Show in all apps" flow. The programs the window starts are replaced by
// scripts next to this test, which only write down that they were called.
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
    write(conf, "# keep me\nPHONE_IP = 10.0.0.5\nROTATE=-90\nMIRROR=yes\nOTHER=1\nPORT=80\n");
    Config c; CHECK(c.load());
    CHECK(c.ip == "10.0.0.5"); CHECK(c.rotate == 270); CHECK(c.mirror); CHECK(c.port == 4747); CHECK(!c.allApps);
    c.rotate = 90; c.allApps = true; QString err; CHECK(c.save(&err));
    const QByteArray out = contents(conf);
    CHECK(out.startsWith("# keep me\nPHONE_IP=10.0.0.5\nROTATE=90\n")); CHECK(out.contains("OTHER=1\n")); CHECK(out.contains("ALL_APPS=yes\n"));
    CHECK(out.count("ROTATE=") == 1);
    Config again; CHECK(again.load() && again.allApps && again.rotate == 90);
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
    testConfig(conf); testAllApps(conf, calls);
    return finish("gui");
}
