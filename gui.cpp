// Phone Webcam: settings window for droidcam-uvc.
//
// Settings go to /etc/droidcam-uvc.conf, which the installer makes writable for
// the user; the service applies changes live. Preview and status come from the
// service's control socket, so the window never opens /dev/video itself and
// can be used while another application has the camera.
#include <QtNetwork>
#include <QtWidgets>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static QString confPath() { return qEnvironmentVariable("DROIDCAM_UVC_CONF", "/etc/droidcam-uvc.conf"); }
static QString sockPath() { return qEnvironmentVariable("DROIDCAM_UVC_SOCK", "/run/droidcam-uvc/control.sock"); }

// ---------- config file: comments and unknown lines are kept ----------
struct Config {
    QString ip, resolution = "auto", fps = "auto"; int rotate = 0, port = 4747; bool mirror = false, fill = false;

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
        const QList<QPair<QString, QString>> values = { { "PHONE_IP", ip }, { "ROTATE", QString::number(rotate) },
            { "MIRROR", mirror ? "yes" : "no" }, { "FILL", fill ? "yes" : "no" },
            { "RESOLUTION", resolution }, { "FPS", fps }, { "PORT", QString::number(port) } };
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
    bool event(QEvent *e) override { if (e->type() == QEvent::DevicePixelRatioChange && resized) resized(); return QWidget::event(e); }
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
    QToolButton *left, *right, *mirror, *fill; QComboBox *res, *rate; QSpinBox *port; QPushButton *find, *start;

    Window()
    {
        setWindowTitle("Phone Webcam");
        setWindowIcon(QIcon::fromTheme("camera-web"));
        preview = new Preview;
        auto button = [](const QString &text, const char *icon, const QString &tip, bool toggle) {
            auto *b = new QToolButton; b->setText(text); b->setIcon(QIcon::fromTheme(icon)); b->setToolTip(tip);
            b->setToolButtonStyle(Qt::ToolButtonTextBesideIcon); b->setCheckable(toggle); b->setAutoRaise(false); return b;
        };
        left = button("Rotate left", "object-rotate-left", "Turn the picture a quarter turn to the left", false);
        right = button("Rotate right", "object-rotate-right", "Turn the picture a quarter turn to the right", false);
        mirror = button("Mirror", "object-flip-horizontal", "Flip left and right. Leave this off for head tracking.", true);
        fill = button("Crop to fill", "transform-crop", "Crop the picture instead of showing black bars", true);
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
        const QString x = QString(" ") + QChar(0xD7) + " ";
        res->addItem("Automatic (each app chooses)", "auto"); res->addItem("1920" + x + "1080", "1080p");
        res->addItem("1280" + x + "720", "720p"); res->addItem("640" + x + "480", "480p");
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
        net->addWidget(rl, 0, 0); net->addLayout(r0, 0, 1); net->addWidget(lbl, 1, 0); net->addLayout(r1, 1, 1);
        auto *st = new QHBoxLayout; st->addWidget(status, 1); st->addWidget(start);
        auto *v = new QVBoxLayout(this);
        v->addWidget(preview, 1); v->addLayout(tools); v->addLayout(net); v->addLayout(st);

        if (!cfg.load()) say("Settings file is missing", "Run the installer again: sudo ./install.sh");
        showConfig();

        // After mirroring, a visual right turn is a left turn of the original picture.
        connect(left, &QToolButton::clicked, this, [this] { turn(-90); });
        connect(right, &QToolButton::clicked, this, [this] { turn(90); });
        connect(mirror, &QToolButton::toggled, this, [this](bool on) { cfg.mirror = on; save(); });
        connect(fill, &QToolButton::toggled, this, [this](bool on) { cfg.fill = on; save(); });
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
        retry.start(1000);
        connectService();
    }
    ~Window() override { dropService(); }

protected:
    // The phone's camera only runs for us while the window can actually be seen.
    void showEvent(QShowEvent *e) override { QWidget::showEvent(e); updatePreviewWish(); }
    void hideEvent(QHideEvent *e) override { QWidget::hideEvent(e); updatePreviewWish(); }
    void changeEvent(QEvent *e) override { QWidget::changeEvent(e); if (e->type() == QEvent::WindowStateChange) updatePreviewWish(); }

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
        const QSignalBlocker a(mirror), b(fill), c(port);
        mirror->setChecked(cfg.mirror); fill->setChecked(cfg.fill); address->setText(cfg.ip);
        res->setCurrentIndex(qMax(0, res->findData(cfg.resolution)));
        rate->setCurrentIndex(qMax(0, rate->findData(cfg.fps))); port->setValue(cfg.port);
    }
    void save()
    {
        QString err;
        if (cfg.save(&err)) return;
        QMessageBox::warning(this, "Settings not saved", "Could not write " + confPath() + ": " + err
                             + "\n\nRun the installer again to fix the permissions.");
        cfg.load(); showConfig();
    }
    void turn(int by) { cfg.rotate = (cfg.rotate + (cfg.mirror ? -by : by) + 360) % 360; save(); }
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
            if (denied) say("No permission to control the camera", "Run the installer again from your own account with sudo.");
            else say("The camera service isn't running", "Apps can't see the phone camera until it is started.");
            status->setText({}); start->setVisible(!denied);
            return;
        }
        fd = s; wish = -1; start->hide();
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
    void gotStatus(const QString &text)
    {
        QHash<QString, QString> s;
        for (const QString &l : text.split('\n')) s[l.section('=', 0, 0)] = l.section('=', 1);
        phone = s["phone"];
        used = s["in_use"] == "1";
        const QString use = used ? "An app is using the camera at " + s["app_size"].replace('x', QChar(0xD7)) + "."
                                 : QString("No app is using the camera right now.");
        if (phone == "streaming") {
            const int got = s["fps"].toInt(), want = cfg.fps.toInt();       // want is 0 for automatic
            QString size = s["phone_size"].replace('x', QChar(0xD7)) + (got ? ", " + s["fps"] + " fps" : QString());
            if (want && got * 100 > want * 115) size += " reduced to " + cfg.fps;
            // The app keeps what it started with; a choice applies when it next opens the camera. Only a lower rate works at once.
            QStringList later;
            if (cfg.resolution != "auto" && s["app_size"].section('x', 1) + "p" != cfg.resolution) later << res->currentText();
            if (want > s["app_fps"].toInt()) later << rate->currentText();
            QString t;
            if (used) t = "Connected over " + s["via"] + " (" + size + "). " + use
                        + (later.isEmpty() ? QString() : " It will get " + later.join(" at ") + " the next time it turns the camera on.");
            else t = "Connected over " + s["via"] + ". No app is using the camera. The phone sends " + size
                   + (cfg.resolution == "auto" ? "; apps can use up to 1920" + QString(QChar(0xD7)) + "1080." : QString("."));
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

#ifndef GUI_TEST
int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    app.setApplicationName("droidcam-uvc-gui"); app.setApplicationDisplayName("Phone Webcam");
    app.setDesktopFileName("droidcam-uvc-gui");
    Window w; w.setWindowTitle({}); w.resize(760, 560); w.show();
    return app.exec();
}
#endif
