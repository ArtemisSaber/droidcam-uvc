// Phone Webcam: settings window for droidcam-uvc.
//
// Settings go to /etc/droidcam-uvc.conf, which the installer makes writable for
// the user; the service applies changes live. Preview and status come from the
// service's control socket, so the window never opens /dev/video itself and
// can be used while another application has the camera.
//
// With --standalone (what the AppImage uses) there is no service: the window
// runs the camera itself, as the user, for as long as it is open: droidcam-pipewire, or
// "droidcam-uvc -u" for a webcam every app can see, which asks for the password.
// Closing the window hides it instead: the app stays in the tray and the camera keeps
// running for other apps, until Phone Webcam is quit from the tray menu. Starting it
// again does not open a second camera: it asks the running one to show its window.
#include <QtDBus>
#include <QtNetwork>
#include <QtWidgets>
#include <QSystemTrayIcon>                    // Qt 6 moved it here, out of QtWidgets
#include <fcntl.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static bool standalone = false;
static QString confPath() { return qEnvironmentVariable("DROIDCAM_UVC_CONF", "/etc/droidcam-uvc.conf"); }
static QString sockPath() { return qEnvironmentVariable("DROIDCAM_UVC_SOCK", "/run/droidcam-uvc/control.sock"); }

// The icon of the window and of the tray: the theme's camera, or the picture the AppImage carries itself.
static QIcon appIcon()
{
    if (QIcon i = QIcon::fromTheme("camera-web"); !i.isNull()) return i;
    return QIcon(QCoreApplication::applicationDirPath() + "/../../droidcam-uvc-gui.svg");
}

// When this program was built. An open window stays what it was when the file is replaced, so it says which one it is.
static QString built() { return QLocale().toString(QFileInfo(QCoreApplication::applicationFilePath()).lastModified(), "d MMM yyyy, HH:mm"); }

// ---------- config file: comments and unknown lines are kept ----------
struct Config {
    QString ip, resolution = "auto", fps = "auto"; int rotate = 0, port = 4747; bool mirror = false, fill = false, center = false, steady = false, autoRotate = false, allApps = false;

    static bool yes(const QString &v) { const auto l = v.toLower(); return l == "yes" || l == "true" || l == "1"; }
    bool load()
    {
        QFile f(confPath());
        if (!f.open(QIODevice::ReadOnly)) return false;
        for (const QString &line : QString::fromUtf8(f.readAll()).split('\n')) {
            const int eq = line.indexOf('=');
            if (eq < 0 || line.trimmed().startsWith('#')) continue;
            const QString k = line.left(eq).trimmed(), v = line.mid(eq + 1).trimmed();
            if (k == "PHONE_IP") ip = v;
            else if (k == "ROTATE") rotate = v.toInt() % 90 ? 0 : ((v.toInt() % 360) + 360) % 360;
            else if (k == "MIRROR") mirror = yes(v);
            else if (k == "FILL") fill = yes(v);
            else if (k == "CENTER_STAGE") center = yes(v);
            else if (k == "AUTO_ROTATE") autoRotate = yes(v);
            else if (k == "STABILIZE") steady = yes(v);
            else if (k == "ALL_APPS") allApps = yes(v);
            else if (k == "RESOLUTION") resolution = v;
            else if (k == "FPS") fps = v;
            else if (k == "PORT" && v.toInt() >= 1024 && v.toInt() <= 65535) port = v.toInt();
        }
        return true;
    }
    bool save(QString *error) const
    {
        QFile f(confPath());
        if (!f.open(QIODevice::ReadWrite | QIODevice::ExistingOnly)) { *error = f.errorString(); return false; }
        QStringList lines = QString::fromUtf8(f.readAll()).split('\n');
        while (!lines.isEmpty() && lines.last().isEmpty()) lines.removeLast();
        QList<QPair<QString, QString>> values = { { "PHONE_IP", ip }, { "ROTATE", QString::number(rotate) },
            { "AUTO_ROTATE", autoRotate ? "yes" : "no" },
            { "MIRROR", mirror ? "yes" : "no" }, { "FILL", fill ? "yes" : "no" }, { "CENTER_STAGE", center ? "yes" : "no" },
            { "STABILIZE", steady ? "yes" : "no" },
            { "RESOLUTION", resolution }, { "FPS", fps }, { "PORT", QString::number(port) } };
        if (standalone) values << qMakePair(QString("ALL_APPS"), QString(allApps ? "yes" : "no"));
        for (const auto &[k, v] : values) {
            bool found = false;
            for (QString &l : lines)
                if (l.section('=', 0, 0).trimmed() == k && l.contains('=')) { l = k + '=' + v; found = true; }
            if (!found) lines << k + '=' + v;
        }
        // Overwrite first, then cut: the service never sees an empty file.
        const QByteArray out = lines.join('\n').toUtf8() + '\n';
        if (!f.seek(0) || f.write(out) != out.size() || !f.flush() || !f.resize(out.size())) { *error = f.errorString(); return false; }
        return true;
    }
};

// ---------- picture area ----------
class Preview : public QWidget {
public:
    QImage image; QString title, hint;
    Preview()
    {
        setMinimumSize(480, 270);
        QSizePolicy p(QSizePolicy::Expanding, QSizePolicy::Expanding); setSizePolicy(p);
    }
    QSize sizeHint() const override { return { 720, 405 }; }
    // Real pixels across the picture, so it is neither stretched nor larger than needed.
    int pixelWidth() const { return qRound(QSizeF(16, 9).scaled(size(), Qt::KeepAspectRatio).width() * devicePixelRatioF()); }
    std::function<void()> resized;
protected:
    void resizeEvent(QResizeEvent *e) override { QWidget::resizeEvent(e); if (resized) resized(); }
#if QT_VERSION >= QT_VERSION_CHECK(6, 6, 0)            // older versions don't tell; the next resize corrects it
    bool event(QEvent *e) override { if (e->type() == QEvent::DevicePixelRatioChange && resized) resized(); return QWidget::event(e); }
#endif
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHints(QPainter::Antialiasing | QPainter::SmoothPixmapTransform);
        QSizeF s = QSizeF(16, 9).scaled(size(), Qt::KeepAspectRatio);
        if (!image.isNull()) s = QSizeF(image.size()).scaled(size(), Qt::KeepAspectRatio);
        const QRectF r(QPointF((width() - s.width()) / 2, (height() - s.height()) / 2), s);
        QPainterPath clip; clip.addRoundedRect(r, 8, 8); p.setClipPath(clip);
        p.fillRect(r, QColor(0x1d, 0x26, 0x30));
        if (!image.isNull()) { p.drawImage(r, image); return; }
        QFont big = font(); big.setPointSizeF(font().pointSizeF() * 1.5); big.setBold(true);
        const QRectF in = r.adjusted(32, 0, -32, 0);
        p.setPen(Qt::white); p.setFont(big);
        p.drawText(QRectF(in.left(), in.top(), in.width(), in.height() / 2 - 4), Qt::AlignHCenter | Qt::AlignBottom | Qt::TextWordWrap, title);
        p.setPen(QColor(0xb8, 0xc4, 0xd0)); p.setFont(font());
        p.drawText(QRectF(in.left(), in.center().y() + 8, in.width(), in.height() / 2 - 8), Qt::AlignHCenter | Qt::AlignTop | Qt::TextWordWrap, hint);
    }
};

// ---------- main window ----------
class Window : public QWidget {
public:
    Config cfg; Preview *preview; QLabel *status; QLineEdit *address;
    QToolButton *left, *right, *mirror, *fill; QCheckBox *center, *steady, *autoRotate; QComboBox *res, *rate; QSpinBox *port; QPushButton *find, *start, *all;

    Window()
    {
        setWindowTitle("Phone Webcam");
        setWindowIcon(appIcon());
        preview = new Preview;
        auto button = [](const QString &text, const char *icon, const QString &tip, bool toggle) {
            auto *b = new QToolButton; b->setText(text); b->setIcon(QIcon::fromTheme(icon)); b->setToolTip(tip);
            b->setToolButtonStyle(Qt::ToolButtonTextBesideIcon); b->setCheckable(toggle); b->setAutoRaise(false); return b;
        };
        left = button("Rotate left", "object-rotate-left", "Turn the picture a quarter turn to the left", false);
        right = button("Rotate right", "object-rotate-right", "Turn the picture a quarter turn to the right", false);
        mirror = button("Mirror", "object-flip-horizontal", "Flip left and right. Leave this off for head tracking.", true);
        fill = button("Crop to fill", "transform-crop", "Crop the picture instead of showing black bars.\nTurned a quarter turn: keep it wide, instead of upright.", true);
        center = new QCheckBox("&Center stage");
        center->setToolTip("Other people nearby stay in view too.\nLeave this off for head tracking.");
        steady = new QCheckBox("&Stabilize");
        steady->setToolTip("For a phone that is held in the hand, or on a desk that shakes.\nIt needs something in the background to go by, not just a plain wall.");
        autoRotate = new QCheckBox("&Auto-rotate");
        autoRotate->setToolTip("Checks which way up your face is, so it needs a face in view.\nAn app gets an upright or wide picture to match when it next opens the camera.");
        status = new QLabel; status->setWordWrap(true); status->setTextFormat(Qt::PlainText);
        address = new QLineEdit; address->setPlaceholderText("Not set (USB cable only)"); address->setClearButtonEnabled(true);
        address->setToolTip("The IP address shown in the DroidCam app.\nA USB cable is always tried first.\n\nDroidCam has no password: while it is open, anyone on the\nsame Wi-Fi can connect to the phone and watch.");
        find = new QPushButton(QIcon::fromTheme("edit-find"), "Find phone");
        find->setToolTip("Look for a phone running DroidCam on your networks");
        start = new QPushButton(QIcon::fromTheme("media-playback-start"), "Start camera service"); start->hide();

        auto *tools = new QHBoxLayout;
        tools->addStretch(); for (auto *b : { left, right, mirror, fill }) tools->addWidget(b);
        tools->addStretch();
        res = new QComboBox;
        res->addItem("Automatic (each app chooses)", "auto"); for (const char *r : { "1080p", "720p", "480p" }) res->addItem(sizeName(r), r);
        res->setToolTip("The size apps get from this camera.\nAn app may still shrink the picture before sending it to others.");
        auto *net = new QGridLayout; net->setColumnStretch(1, 1);
        auto *rl = new QLabel("&Resolution:"); rl->setBuddy(res);
        auto *lbl = new QLabel("Phone &Wi-Fi address:"); lbl->setBuddy(address);
        rate = new QComboBox; rate->addItem("Automatic", "auto");
        for (const char *f : { "60", "30", "24", "15" }) rate->addItem(QString(f) + " fps", f);
        rate->setToolTip("The frame rate apps get from this camera.\nThe phone sets the maximum: for 60 fps, also choose 60 as\nTarget FPS in DroidCam's settings on the phone.");
        port = new QSpinBox; port->setRange(1024, 65535); port->setButtonSymbols(QAbstractSpinBox::NoButtons); port->setKeyboardTracking(false);
        port->setToolTip("Must match the port shown in the DroidCam app. The default is 4747.\nIt is used over a USB cable too.");
        auto *fl = new QLabel("&Frame rate:"); fl->setBuddy(rate);
        auto *pl = new QLabel("&Port:"); pl->setBuddy(port);
        auto *r0 = new QHBoxLayout; r0->addWidget(res, 1); r0->addWidget(fl); r0->addWidget(rate);
        auto *r1 = new QHBoxLayout; r1->addWidget(address, 1); r1->addWidget(pl); r1->addWidget(port); r1->addWidget(find);
        net->addWidget(rl, 0, 0); net->addLayout(r0, 0, 1); net->addWidget(lbl, 4, 0); net->addLayout(r1, 4, 1);
        auto *cl = new QLabel("Zooms in on your face and follows it. Limits the resolution to 720p.");
        cl->setWordWrap(true); cl->setForegroundRole(QPalette::PlaceholderText);
        net->addWidget(center, 1, 0); net->addWidget(cl, 1, 1);
        auto *sl = new QLabel("Evens out camera shake. Cuts a little off the edges.");
        sl->setWordWrap(true); sl->setForegroundRole(QPalette::PlaceholderText);
        net->addWidget(steady, 2, 0); net->addWidget(sl, 2, 1);
        auto *al = new QLabel("Turns the picture when your face isn't upright, a quarter turn at a time.");
        al->setWordWrap(true); al->setForegroundRole(QPalette::PlaceholderText);
        net->addWidget(autoRotate, 3, 0); net->addWidget(al, 3, 1);
        all = new QPushButton(QIcon::fromTheme("camera-web"), {}); all->setVisible(standalone);
        net->addWidget(all, 5, 1, Qt::AlignLeft);
        auto *made = new QLabel("Built " + built()); made->setForegroundRole(QPalette::PlaceholderText);
        net->addWidget(made, 5, 1, Qt::AlignRight | Qt::AlignVCenter);
        auto *st = new QHBoxLayout; st->addWidget(status, 1); st->addWidget(start);
        auto *v = new QVBoxLayout(this);
        v->addWidget(preview, 1); v->addLayout(tools); v->addLayout(net); v->addLayout(st);

        if (!cfg.load()) say("Settings file is missing", standalone ? "Could not create " + confPath() : "Run the installer again: sudo ./install.sh");
        showConfig();

        // After mirroring, a visual right turn is a left turn of the original picture.
        connect(left, &QToolButton::clicked, this, [this] { turn(-90); });
        connect(right, &QToolButton::clicked, this, [this] { turn(90); });
        connect(mirror, &QToolButton::toggled, this, [this](bool on) { cfg.mirror = on; save(); });
        connect(fill, &QToolButton::toggled, this, [this](bool on) { cfg.fill = on; save(); showChoices(); });
        connect(center, &QCheckBox::toggled, this, [this](bool on) { cfg.center = on; save(); showChoices(); });
        connect(autoRotate, &QCheckBox::toggled, this, [this](bool on) { cfg.autoRotate = on; save(); showChoices(); });
        connect(steady, &QCheckBox::toggled, this, [this](bool on) { cfg.steady = on; save(); });
        connect(all, &QPushButton::clicked, this, [this] { if (cfg.allApps) setAllApps(false); else askAllApps(); });
        connect(res, &QComboBox::activated, this, [this] { setResolution(res->currentData().toString()); });
        connect(rate, &QComboBox::activated, this, [this] { const QString f = rate->currentData().toString(); if (f != cfg.fps) { cfg.fps = f; save(); } });
        connect(port, &QSpinBox::valueChanged, this, [this](int p) { if (p != cfg.port) { cfg.port = p; save(); } });
        connect(address, &QLineEdit::editingFinished, this, [this] { setAddress(address->text().trimmed()); });
        connect(find, &QPushButton::clicked, this, [this] { findPhone(); });
        connect(start, &QPushButton::clicked, this, [this] {
            start->setEnabled(false);
            auto *p = new QProcess(this);                 // systemd asks for the password through polkit
            connect(p, &QProcess::finished, this, [this, p] { start->setEnabled(true); p->deleteLater(); connectService(); });
            connect(p, &QProcess::errorOccurred, this, [this, p] { start->setEnabled(true); p->deleteLater(); });
            p->start("systemctl", { "start", "droidcam-uvc.service" });
        });
        settle.setSingleShot(true); settle.setInterval(200);
        connect(&settle, &QTimer::timeout, this, [this] { updatePreviewWish(); });
        preview->resized = [this] { settle.start(); };
        connect(&retry, &QTimer::timeout, this, [this] { if (fd < 0) connectService(); });
        if (standalone) watchSleep();
        if (standalone && QSystemTrayIcon::isSystemTrayAvailable()) makeTray();
        retry.start(standalone ? 250 : 1000);
        connectService();
    }
    ~Window() override
    {
        dropService();
        if (!camera) return;
        camera->disconnect(this); camera->terminate();
        if (!camera->waitForFinished(2000)) { camera->kill(); camera->waitForFinished(500); }
    }

    // Bring the window back: from the tray, or from a start that found one already running.
    void showWindow() { show(); raise(); activateWindow(); }

protected:
    // The phone's camera only runs for us while the window can actually be seen.
    void showEvent(QShowEvent *e) override { QWidget::showEvent(e); updatePreviewWish(); }
    void hideEvent(QHideEvent *e) override { QWidget::hideEvent(e); updatePreviewWish(); }
    void changeEvent(QEvent *e) override { QWidget::changeEvent(e); if (e->type() == QEvent::WindowStateChange) updatePreviewWish(); }
    void closeEvent(QCloseEvent *e) override
    {
        if (!tray) { QWidget::closeEvent(e); return; }
        hide();                                  // the camera keeps running; quit it from the tray menu
        e->ignore();
    }

private:
    int fd = -1; QSocketNotifier *notifier = nullptr; QTimer retry, settle; QByteArray buf = QByteArray(1 << 16, 0);
    QByteArray jpeg; quint32 jpegId = 0;
    int wish = -1; QString phone; bool used = false;

    void say(const QString &title, const QString &hint)
    {
        preview->image = {}; preview->title = title; preview->hint = hint; preview->update();
    }
    void showConfig()
    {
        const QSignalBlocker a(mirror), b(fill), c(port), d(center), e(steady), g(autoRotate);
        all->setText(cfg.allApps ? "Turn off for all apps" : "Show in all apps");
        all->setToolTip(cfg.allApps ? "Go back to a camera that needs no password.\nOnly apps that support PipeWire cameras can see that one."
            : "Make the phone a normal webcam (/dev/video) that every app can see.\nAsks for your password each time Phone Webcam starts.");
        mirror->setChecked(cfg.mirror); fill->setChecked(cfg.fill); center->setChecked(cfg.center); steady->setChecked(cfg.steady); autoRotate->setChecked(cfg.autoRotate); showChoices(); address->setText(cfg.ip);
        res->setCurrentIndex(qMax(0, res->findData(cfg.resolution)));
        rate->setCurrentIndex(qMax(0, rate->findData(cfg.fps))); port->setValue(cfg.port);
    }
    // Turned a quarter turn, apps get an upright picture, unless it is cropped to a wide one.
    bool upright() const { return cfg.rotate % 180 && !cfg.fill; }
    QString sizeName(const QString &r) const
    {
        const QString x = QString(" ") + QChar(0xD7) + " ", h = r.chopped(1), w = r == "1080p" ? "1920" : r == "720p" ? "1280" : "640";
        return upright() ? h + x + w : w + x + h;
    }
    // Center stage never has black bars to crop, and 1080p can't be chosen with it. The choices are kept for later.
    void showChoices()
    {
        fill->setEnabled(!cfg.center || cfg.rotate % 180 || cfg.autoRotate);
        left->setEnabled(!cfg.autoRotate); right->setEnabled(!cfg.autoRotate);
        for (int i = 1; i < res->count(); i++) res->setItemText(i, sizeName(res->itemData(i).toString()));
        if (auto *m = qobject_cast<QStandardItemModel *>(res->model())) m->item(res->findData("1080p"))->setEnabled(!cfg.center);
    }
    void save()
    {
        QString err;
        if (cfg.save(&err)) return;
        QMessageBox::warning(this, "Settings not saved", "Could not write " + confPath() + ": " + err
                             + (standalone ? "" : "\n\nRun the installer again to fix the permissions."));
        cfg.load(); showConfig();
    }
    void turn(int by) { cfg.rotate = (cfg.rotate + (cfg.mirror ? -by : by) + 360) % 360; save(); showChoices(); }
    void setResolution(const QString &r)
    {
        if (r == cfg.resolution) return;
        cfg.resolution = r; save();
    }
    void setAddress(const QString &ip)
    {
        if (ip == cfg.ip) return;
        if (!ip.isEmpty() && !QRegularExpression("^[0-9A-Fa-f.:]{2,45}(%[A-Za-z0-9._-]{1,15})?$").match(ip).hasMatch()) {
            status->setText("\"" + ip + "\" is not a valid address."); address->setText(cfg.ip); return;
        }
        cfg.ip = ip; address->setText(ip); save();
    }

    // ---------- standalone: run the camera ourselves ----------
    QProcess *camera = nullptr; QString cameraError; QElapsedTimer cameraStopped; bool restarting = false, asWebcam = false;
    // The AppImage's libraries for this window must not reach PipeWire, which loads plugins from the system.
    static QProcessEnvironment cameraEnv()
    {
        auto env = QProcessEnvironment::systemEnvironment();
        if (qEnvironmentVariableIsSet("APPDIR")) env.insert("LD_LIBRARY_PATH", QCoreApplication::applicationDirPath() + "/../lib/camera");
        return env;
    }
    void runCamera()
    {
        if (camera && camera->state() != QProcess::NotRunning) return;
        if (cameraError.isEmpty()) say("Starting the camera" + QString(QChar(0x2026)), "");
        else say("The camera could not be started", cameraError);
        if (cameraStopped.isValid() && cameraStopped.elapsed() < 2000) return;       // don't restart in a tight loop
        if (!camera) {
            camera = new QProcess(this);
            camera->setProcessEnvironment(cameraEnv());
            camera->setChildProcessModifier([] { prctl(PR_SET_PDEATHSIG, SIGTERM); });      // never outlives the window
            connect(camera, &QProcess::readyReadStandardError, this, [this] {
                const QByteArray out = camera->readAllStandardError();
                fwrite(out.constData(), 1, out.size(), stderr);
                const QString last = QString::fromUtf8(out.trimmed().split('\n').last());
                if (!last.isEmpty()) cameraError = last;
                if (out.contains("unplugged for sleep")) sleepLock = {};                 // the PC may sleep now
            });
            connect(camera, &QProcess::errorOccurred, this, [this](QProcess::ProcessError e) {
                if (e == QProcess::FailedToStart) { cameraError = camera->errorString(); cameraStopped.start(); }
            });
            connect(camera, &QProcess::finished, this, [this] {
                sleepLock = {};
                if (restarting) { restarting = false; cameraStopped.invalidate(); cameraError.clear(); return; }
                cameraStopped.start();
                if (!asWebcam) return;
                // Never ask for the password again unasked: go back to the camera that needs none.
                cfg.allApps = false; save(); showConfig();
                auto *m = new QMessageBox(QMessageBox::Warning, "Not shown in all apps", cameraError
                    + "\n\nThe camera is still available to apps that support PipeWire cameras.", QMessageBox::Ok, this);
                m->setAttribute(Qt::WA_DeleteOnClose); m->open();
                cameraStopped.invalidate(); cameraError.clear();
            });
        }
        asWebcam = cfg.allApps;
        const QString bin = QCoreApplication::applicationDirPath();
        camera->setProgram(bin + (asWebcam ? "/droidcam-uvc" : "/droidcam-pipewire"));
        camera->setArguments({ "-c", confPath(), asWebcam ? "-u" : "-s", QFileInfo(sockPath()).path() });
        if (asWebcam) holdSleep();
        camera->start(QIODevice::ReadOnly);
    }
    void setAllApps(bool on) { cfg.allApps = on; save(); showConfig(); restartCamera(); }
    // The system's password prompt can't have a message of its own, so say here what it is for.
    void askAllApps()
    {
        auto *m = new QMessageBox(QMessageBox::Information, "Show in all apps", "Your system will now ask for your password", QMessageBox::Cancel, this);
        m->setInformativeText("To work in every app, your phone has to look like a USB webcam plugged into this PC. "
            "Linux allows only an administrator (root) to do that.\n\n"
            "Root access is used only to open a virtual USB port. The camera itself runs without it, nothing is installed, "
            "and Phone Webcam never sees your password.\n\n"
            "The prompt will mention \"Phone-Webcam.service\". It returns each time you start Phone Webcam, until you turn this off.");
        m->setDefaultButton(m->addButton("Continue", QMessageBox::AcceptRole));
        m->setAttribute(Qt::WA_DeleteOnClose);
        connect(m, &QMessageBox::finished, this, [this, m] {
            if (m->buttonRole(m->clickedButton()) == QMessageBox::AcceptRole) setAllApps(true);
        });
        m->open();
    }
    void restartCamera()
    {
        if (!standalone || !camera || camera->state() == QProcess::NotRunning) return;
        restarting = true; camera->terminate();          // the retry timer starts the other one
    }

    // The kernel refuses to sleep while a USB/IP device is attached, so the webcam is unplugged first.
    // It keeps the port open meanwhile, so waking up doesn't ask for the password.
    QDBusUnixFileDescriptor sleepLock; QTimer sleepSignal;
    static QDBusInterface &logind()
    {
        static QDBusInterface i("org.freedesktop.login1", "/org/freedesktop/login1", "org.freedesktop.login1.Manager", QDBusConnection::systemBus());
        return i;
    }
    void holdSleep()
    {
        const QDBusReply<QDBusUnixFileDescriptor> r = logind().call("Inhibit", "sleep", "Phone Webcam", "Unplugging the virtual webcam", "delay");
        if (r.isValid()) sleepLock = r.value();
    }
    void watchSleep()
    {
        // D-Bus signals need a real slot, which this class has none of (no moc): QTimer::start() is one.
        sleepSignal.setSingleShot(true); sleepSignal.setInterval(0);
        QDBusConnection::systemBus().connect("org.freedesktop.login1", "/org/freedesktop/login1", "org.freedesktop.login1.Manager",
                                             "PrepareForSleep", &sleepSignal, SLOT(start()));
        connect(&sleepSignal, &QTimer::timeout, this, [this] {
            if (!asWebcam || !camera || camera->state() != QProcess::Running || fd < 0) { sleepLock = {}; return; }
            const bool sleeping = logind().property("PreparingForSleep").toBool();
            if (!sleeping) holdSleep();
            ::kill(camera->processId(), sleeping ? SIGUSR1 : SIGUSR2);
        });
    }

    // ---------- service connection ----------
    void connectService()
    {
        if (fd >= 0) return;
        const QByteArray path = QFile::encodeName(sockPath());
        sockaddr_un a = {}; a.sun_family = AF_UNIX; qstrncpy(a.sun_path, path.constData(), sizeof a.sun_path);
        const int s = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        if (s < 0 || ::connect(s, reinterpret_cast<sockaddr *>(&a), sizeof a) < 0) {
            const bool denied = errno == EACCES;
            if (s >= 0) ::close(s);
            if (standalone) { status->setText({}); runCamera(); return; }
            if (denied) say("No permission to control the camera", "Run the installer again from your own account with sudo.");
            else say("The camera service isn't running", "Apps can't see the phone camera until it is started.");
            status->setText({}); start->setVisible(!denied);
            return;
        }
        fd = s; wish = -1; start->hide(); cameraError.clear();
        notifier = new QSocketNotifier(fd, QSocketNotifier::Read, this);
        connect(notifier, &QSocketNotifier::activated, this, [this] { readService(); });
        updatePreviewWish();
    }
    void dropService()
    {
        if (notifier) { notifier->setEnabled(false); notifier->deleteLater(); notifier = nullptr; }
        if (fd >= 0) ::close(fd);
        fd = -1; phone.clear(); used = false;
    }
    void updatePreviewWish()
    {
        const int now = isVisible() && !isMinimized() ? qBound(320, preview->pixelWidth(), 1920) : 0;
        if (fd < 0 || now == wish) return;
        const char m[3] = { now ? 'v' : 'x', char(now & 255), char(now >> 8) };
        if (::send(fd, m, sizeof m, MSG_NOSIGNAL) == sizeof m) wish = now;
    }
    void readService()
    {
        for (;;) {
            const ssize_t n = ::recv(fd, buf.data(), buf.size(), 0);
            if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
            if (n <= 0) { dropService(); connectService(); return; }
            if (buf[0] == 'S') gotStatus(QString::fromUtf8(buf.constData() + 1, n - 1));
            else if (buf[0] == 'P') gotPart(n - 1);
        }
    }
    // A picture arrives in pieces; one with a missing piece is dropped.
    void gotPart(qsizetype n)
    {
        struct { quint32 id, offset, total; } p;
        if (n <= qsizetype(sizeof p)) return;
        memcpy(&p, buf.constData() + 1, sizeof p); n -= sizeof p;
        if (p.offset == 0) { jpeg.clear(); jpegId = p.id; }
        if (p.id != jpegId || p.offset != quint32(jpeg.size()) || p.total > (8u << 20) || p.offset + n > p.total) return;
        jpeg.append(buf.constData() + 1 + sizeof p, n);
        if (quint32(jpeg.size()) < p.total || phone != "streaming") return;
        QImage i = QImage::fromData(jpeg, "JPEG");
        if (!i.isNull()) { preview->image = i; preview->update(); }
    }
public:
    // ---------- tray: the app outlives the window ----------
    QSystemTrayIcon *tray = nullptr;
    // The constructor builds the tray only where the desktop has one; the test, which has none, calls this itself.
    void makeTray()
    {
        tray = new QSystemTrayIcon(appIcon(), this);
        tray->setToolTip("Phone Webcam");
        auto *menu = new QMenu;
        menu->addAction("Show window", this, [this] { showWindow(); });
        menu->addAction("Quit", this, [] { QApplication::quit(); });
        tray->setContextMenu(menu);
        connect(tray, &QSystemTrayIcon::activated, this, [this](QSystemTrayIcon::ActivationReason r) {
            if (r != QSystemTrayIcon::Trigger && r != QSystemTrayIcon::DoubleClick) return;
            if (isVisible() && !isMinimized()) hide();
            else showWindow();
        });
        tray->show();
        qApp->setQuitOnLastWindowClosed(false);            // closing the window is not quitting
    }

    void gotStatus(const QString &text)
    {
        QHash<QString, QString> s;
        for (const QString &l : text.split('\n')) s[l.section('=', 0, 0)] = l.section('=', 1);
        phone = s["phone"];
        used = s["in_use"] == "1";
        // Keep what auto-rotate found: the picture then starts that way next time, and stays when it is turned off.
        if (cfg.autoRotate && s.contains("rotate") && s["rotate"].toInt() != cfg.rotate) {
            cfg.rotate = s["rotate"].toInt(); QString err; cfg.save(&err); showChoices();
        }
        const QString use = used ? "An app is using the camera at " + s["app_size"].replace('x', QChar(0xD7)) + "."
                                 : QString("No app is using the camera right now.");
        if (phone == "streaming") {
            const int got = s["fps"].toInt(), want = cfg.fps.toInt();       // want is 0 for automatic
            QString size = s["phone_size"].replace('x', QChar(0xD7)) + (got ? ", " + s["fps"] + " fps" : QString());
            if (want && got * 100 > want * 115) size += " reduced to " + cfg.fps;
            // The app keeps what it started with; a choice applies when it next opens the camera. Only a lower rate works at once.
            QStringList later;
            const int appW = s["app_size"].section('x', 0, 0).toInt(), appH = s["app_size"].section('x', 1).toInt();
            const QString app = QString::number(qMin(appW, appH)) + "p";
            const QString chosen = cfg.center && (cfg.resolution == "1080p" || (cfg.resolution == "auto" && app == "1080p")) ? "720p" : cfg.resolution;
            if ((chosen != "auto" && app != chosen) || (appH > appW) != upright()) later << sizeName(chosen == "auto" ? app : chosen);
            if (want > s["app_fps"].toInt()) later << rate->currentText();
            QString t;
            if (used) t = "Connected over " + s["via"] + " (" + size + "). " + use
                        + (later.isEmpty() ? QString() : " It will get " + later.join(" at ") + " the next time it turns the camera on.");
            else t = "Connected over " + s["via"] + ". No app is using the camera. The phone sends " + size
                   + (cfg.resolution == "auto" ? "; apps can use up to " + sizeName(cfg.center ? "720p" : "1080p") + "." : QString("."));
            if (want == 60 && got && got < 50) t += " For 60 fps, also set Target FPS to 60 in DroidCam's settings on the phone.";
            status->setText(t);
            return;
        }
        status->setText(use);
        if (phone == "app-closed") say("DroidCam isn't open on the phone", "Unlock the phone and open DroidCam. It has to stay on screen. If it is open, check that it shows port " + QString::number(cfg.port) + ".");
        else if (phone == "usb-app-closed") say("DroidCam isn't open on the phone", "The phone is plugged in. Unlock it, tap Trust if it asks, and open DroidCam. If it is open, check that it shows port " + QString::number(cfg.port) + ".");
        else if (phone == "unreachable") say("Can't reach the phone", "Nothing answers at " + cfg.ip + ". Check that the phone and this PC are on the same Wi-Fi, or click Find phone.");
        else if (phone == "bad-address") say("The phone address isn't valid", "Enter the Wi-Fi IP shown in DroidCam, or click Find phone.");
        else if (phone == "no-address") say("No phone connected", "Plug in the phone with a USB cable, or open DroidCam and click Find phone.");
        else if (phone == "no-video") say("The phone isn't sending video", "Another program may be connected to DroidCam. Close and reopen DroidCam on the phone.");
        else if (phone == "switching") say("Changing the resolution" + QString(QChar(0x2026)), "");
        else say("Connecting to the phone" + QString(QChar(0x2026)), "");
    }

private:
    // ---------- look for DroidCam on the directly connected networks ----------
    void findPhone()
    {
        QSet<QHostAddress> own; QSet<quint32> hosts;
        for (const auto &i : QNetworkInterface::allInterfaces()) {
            const auto f = i.flags();
            if (!(f & QNetworkInterface::IsRunning) || (f & QNetworkInterface::IsLoopBack)) continue;
            for (const auto &e : i.addressEntries()) {
                if (e.ip().protocol() != QAbstractSocket::IPv4Protocol) continue;
                own << e.ip();
                const quint32 ip = e.ip().toIPv4Address(), mask = e.prefixLength() >= 24 ? e.netmask().toIPv4Address() : 0xffffff00u;
                for (quint32 h = (ip & mask) + 1; h < (ip | ~mask); h++) hosts << h;
            }
        }
        find->setEnabled(false); find->setText("Searching" + QString(QChar(0x2026)));
        auto *scan = new QObject(this); auto found = std::make_shared<QStringList>();
        const quint16 port = cfg.port;
        for (const quint32 h : hosts) {
            const QHostAddress a(h);
            if (own.contains(a)) continue;
            auto *s = new QTcpSocket(scan);
            connect(s, &QTcpSocket::connected, scan, [s, a, found] { *found << a.toString(); s->abort(); });
            s->connectToHost(a, port);
        }
        QTimer::singleShot(2500, scan, [this, scan, found] {
            scan->deleteLater(); find->setEnabled(true); find->setText("Find phone");
            // The service may already hold DroidCam's only connection, so a working phone counts as found.
            if (found->isEmpty() && phone == "streaming") return;
            if (found->isEmpty()) {
                QMessageBox::information(this, "No phone found", "Open DroidCam on the phone, keep it on screen, and make sure "
                    "the phone is on the same Wi-Fi as this PC. The port here must match the one DroidCam shows.\n\nA USB cable works without any of this.");
                return;
            }
            QString pick = found->first();
            if (found->size() > 1) {
                bool ok; pick = QInputDialog::getItem(this, "Several phones found", "Use the phone at:", *found, 0, false, &ok);
                if (!ok) return;
            }
            setAddress(pick);
        });
    }
};

// Settings and socket belong to the user. Settings of an installed service are taken over the first time.
static void prepareStandalone()
{
    standalone = true;
    const QString conf = QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation) + "/droidcam-uvc.conf";
    const QString run = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation) + "/droidcam-uvc";
    if (!qEnvironmentVariableIsSet("DROIDCAM_UVC_CONF")) qputenv("DROIDCAM_UVC_CONF", QFile::encodeName(conf));
    if (!qEnvironmentVariableIsSet("DROIDCAM_UVC_SOCK")) qputenv("DROIDCAM_UVC_SOCK", QFile::encodeName(run + "/control.sock"));
    QDir().mkpath(QFileInfo(sockPath()).path());
    if (QFile::exists(confPath())) return;
    QDir().mkpath(QFileInfo(confPath()).path());
    if (!QFile::copy("/etc/droidcam-uvc.conf", confPath()))
        QFile::copy(QCoreApplication::applicationDirPath() + "/droidcam-uvc.conf", confPath());
    QFile::setPermissions(confPath(), QFile::ReadOwner | QFile::WriteOwner);
}

// ---------- one instance ----------
// The tray keeps an instance running after its window is closed, and DroidCam accepts only one
// connection, so a second start must not be a second camera. A start that finds the socket of a
// running one asks it to show its window and exits. The socket lives in the user's runtime dir,
// like the standalone control socket.
// Returns: >= 0 the listening socket to answer on, 1 another instance is running, -1 no lock
// could be taken and this start runs without one.
static int instanceLock(const QString &path)
{
    const QByteArray name = QFile::encodeName(path);
    sockaddr_un a = {};
    if (name.isEmpty() || name.size() + 1 > ssize_t(sizeof a.sun_path)) return -1;
    a.sun_family = AF_UNIX;
    qstrncpy(a.sun_path, name.constData(), sizeof a.sun_path);
    QDir().mkpath(QFileInfo(path).path());
    for (int attempt = 0; attempt < 2; attempt++) {
        int s = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
        if (s < 0) return -1;
        if (::connect(s, reinterpret_cast<sockaddr *>(&a), sizeof a) == 0) { ::close(s); return 1; }
        if (errno != ENOENT && errno != ECONNREFUSED) { ::close(s); return -1; }
        ::close(s);
        ::unlink(name.constData());                          // the socket of an instance that died
        // Non-blocking, so the check below never waits.
        s = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        if (s >= 0 && ::bind(s, reinterpret_cast<sockaddr *>(&a), sizeof a) == 0 && ::listen(s, 4) == 0) {
            // Two starts at once can unlink and rebind under each other. Connect to the name
            // and see whether this socket is what accepts it: only its owner can.
            int v = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
            bool mine = true;                                // nothing to check with: keep the lock
            if (v >= 0) {
                if (::connect(v, reinterpret_cast<sockaddr *>(&a), sizeof a) == 0)
                    mine = ::accept4(s, nullptr, nullptr, SOCK_CLOEXEC) >= 0;
                else if (errno == ENOENT || errno == ECONNREFUSED) mine = false;   // the name is not this socket's
                ::close(v);
            }
            if (!mine) { ::close(s); return 1; }             // the other start owns it after all
            return s;
        }
        if (s >= 0) ::close(s);                              // raced: ask the winner instead, once more
    }
    return -1;
}

#ifndef GUI_TEST
int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    app.setApplicationName("droidcam-uvc-gui"); app.setApplicationDisplayName("Phone Webcam");
    app.setDesktopFileName("droidcam-uvc-gui");
    if (app.arguments().contains("--standalone")) prepareStandalone();
    fprintf(stderr, "Phone Webcam, built %s\n", qPrintable(built()));
    const QString run = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
    const int lock = run.isEmpty() ? -1 : instanceLock(run + "/droidcam-uvc/instance.sock");
    if (lock == 1) { fprintf(stderr, "Phone Webcam is already running.\n"); return 0; }
    Window w; w.setWindowTitle({}); w.resize(760, 560); w.show();
    if (lock >= 0) {
        auto *watch = new QSocketNotifier(lock, QSocketNotifier::Read, &app);
        QObject::connect(watch, &QSocketNotifier::activated, &app, [lock, &w] {
            while (::accept4(lock, nullptr, nullptr, SOCK_CLOEXEC) >= 0) { }        // starts that hand over
            w.showWindow();
        });
    }
    return app.exec();
}
#endif
