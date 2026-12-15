// main.cpp — compact Qt tray/control panel that drives the layer-shell
// overlay (overlay.c, run as a child process with --overlay).
#include <QAction>
#include <QApplication>
#include <QButtonGroup>
#include <QCheckBox>
#include <QCloseEvent>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusVirtualObject>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QGridLayout>
#include <QImage>
#include <QImageReader>
#include <QHBoxLayout>
#include <QIcon>
#include <QLabel>
#include <QMenu>
#include <QProcess>
#include <QPushButton>
#include <QSettings>
#include <QSlider>
#include <QStandardPaths>
#include <QSystemTrayIcon>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>
#include <QWidget>
#include <cstdio>
#include <functional>
#include <cstring>

extern "C" int overlay_main(int argc, char **argv);

static const char *kAnchors[9] = {
    "top-left", "top", "top-right",
    "left", "center", "right",
    "bottom-left", "bottom", "bottom-right",
};
static const char *kAnchorGlyphs[9] = {
    "\u2196", "\u2191", "\u2197",
    "\u2190", "\u25cf", "\u2192",
    "\u2199", "\u2193", "\u2198",
};
static const int kSizes[4] = { 25, 50, 100, 200 };

static int sizeIndex(int pct)
{
    int best = 0, bestd = pct > kSizes[0] ? pct - kSizes[0] : kSizes[0] - pct;
    for (int i = 1; i < 4; i++) {
        int d = pct > kSizes[i] ? pct - kSizes[i] : kSizes[i] - pct;
        if (d < bestd) { best = i; bestd = d; }
    }
    return best;
}

// D-Bus object the KWin pointer script calls into.
class PointerService : public QDBusVirtualObject {
public:
    PointerService(std::function<void(int, int)> cb, QObject *parent)
        : QDBusVirtualObject(parent), m_cb(std::move(cb)) {}
    QString introspect(const QString &path) const override
    {
        if (path == "/Pointer")
            return "<interface name=\"org.gifdesktop.Pointer\">"
                   "<method name=\"Move\"><arg name=\"x\" type=\"i\"/>"
                   "<arg name=\"y\" type=\"i\"/></method></interface>";
        return QString();
    }
    bool handleMessage(const QDBusMessage &message,
                       const QDBusConnection &connection) override
    {
        Q_UNUSED(connection);
        if (message.interface() == "org.gifdesktop.Pointer" &&
            message.member() == "Move") {
            const QList<QVariant> args = message.arguments();
            if (args.size() >= 2)
                m_cb(args[0].toInt(), args[1].toInt());
            connection.send(message.createReply());
            return true;
        }
        return false;
    }

private:
    std::function<void(int, int)> m_cb;
};

static int anchorIndexOf(const QString &name)
{
    for (int i = 0; i < 9; i++)
        if (name == kAnchors[i])
            return i;
    return -1;
}

class Panel : public QWidget {
public:
    Panel(const QString &initialFile);

protected:
    void closeEvent(QCloseEvent *e) override;

private:
    void send(const QString &line);
    void pushAll();
    void onOverlayOutput();
    void setAnchor(int idx, bool notify);
    QString prepareFile(const QString &path);
    void updateFileLabel();
    void save();
    void setupPointerHelper();
    void unloadKwinScript();
    void onPointerMove(int x, int y);
    void showControls()
    {
        show();
        raise();
        activateWindow();
    }
    void quit()
    {
        quitting = true;
        save();
        if (proc && proc->state() == QProcess::Running) {
            send("quit");
            if (!proc->waitForFinished(700))
                proc->kill();
        }
        unloadKwinScript();
        if (tray)
            tray->hide();
        qApp->quit();
    }

    QProcess *proc = nullptr;
    QSettings *settings = nullptr;
    QSystemTrayIcon *tray = nullptr;

    QLabel *lblFile = nullptr;
    QLabel *lblSize = nullptr;
    QLabel *lblOpacity = nullptr;
    QSlider *slSize = nullptr;
    QSlider *slOpacity = nullptr;
    QCheckBox *chkClick = nullptr;
    QCheckBox *chkHover = nullptr;
    QButtonGroup *anchorGroup = nullptr;
    QAction *actShow = nullptr;
    QAction *actClick = nullptr;
    QAction *actVis = nullptr;

    QString file;
    QString anchor = "top-left";
    int pct = 25;
    int opacity = 100;
    int mx = 0, my = 0;
    bool clickthrough = true;
    bool visible = true;
    bool hoverhide = false;
    QString errorMsg;
    bool kwinScriptLoaded = false;
    bool ptrValid = false;
    int ptrX = 0, ptrY = 0;
    bool quitting = false;
};

Panel::Panel(const QString &initialFile)
{
    settings = new QSettings("gifondesktop", "gifondesktop", this);
    file = settings->value("file", initialFile).toString();
    if (!initialFile.isEmpty())
        file = initialFile;
    pct = settings->value("pct", 25).toInt();
    opacity = settings->value("opacity", 100).toInt();
    anchor = settings->value("anchor", "top-left").toString();
    mx = settings->value("mx", 0).toInt();
    my = settings->value("my", 0).toInt();
    clickthrough = settings->value("clickthrough", true).toBool();
    visible = settings->value("visible", true).toBool();
    hoverhide = settings->value("hoverhide", false).toBool();
    pct = kSizes[sizeIndex(pct)];
    if (opacity < 0 || opacity > 100) opacity = 100;

    setWindowTitle("gifdesktop");
    setFixedWidth(200);
    QIcon icon(QCoreApplication::applicationDirPath() + "/icon.svg");
    if (icon.isNull())
        icon = QIcon::fromTheme("image-x-generic");
    setWindowIcon(icon);
    setStyleSheet("QSlider::groove:horizontal{height:4px;}"
                  "QSlider::handle:horizontal{width:10px;margin:-4px 0;}"
                  "QToolButton{font-size:12px;}");

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(8, 8, 8, 8);
    root->setSpacing(6);

    // file picker
    auto *btnPick = new QPushButton("Choose image\u2026", this);
    root->addWidget(btnPick);
    lblFile = new QLabel(this);
    QFont small = lblFile->font();
    small.setPointSizeF(small.pointSizeF() * 0.85);
    lblFile->setFont(small);
    lblFile->setStyleSheet("color: palette(mid);");
    root->addWidget(lblFile);

    // anchor grid + sliders side by side
    auto *mid = new QHBoxLayout();
    mid->setSpacing(6);
    auto *grid = new QGridLayout();
    grid->setSpacing(1);
    anchorGroup = new QButtonGroup(this);
    anchorGroup->setExclusive(true);
    for (int i = 0; i < 9; i++) {
        auto *b = new QToolButton(this);
        b->setText(kAnchorGlyphs[i]);
        b->setCheckable(true);
        b->setFixedSize(22, 22);
        b->setToolTip(kAnchors[i]);
        b->setProperty("anchorName", kAnchors[i]);
        anchorGroup->addButton(b, i);
        grid->addWidget(b, i / 3, i % 3);
    }
    mid->addLayout(grid);

    auto *sliders = new QVBoxLayout();
    sliders->setSpacing(1);
    lblSize = new QLabel(this);
    slSize = new QSlider(Qt::Horizontal, this);
    slSize->setRange(0, 3);
    slSize->setPageStep(1);
    slSize->setTickPosition(QSlider::TicksBelow);
    slSize->setTickInterval(1);
    slSize->setValue(sizeIndex(pct));
    lblOpacity = new QLabel(this);
    slOpacity = new QSlider(Qt::Horizontal, this);
    slOpacity->setRange(0, 100);
    slOpacity->setValue(opacity);
    sliders->addWidget(lblSize);
    sliders->addWidget(slSize);
    sliders->addWidget(lblOpacity);
    sliders->addWidget(slOpacity);
    mid->addLayout(sliders, 1);
    root->addLayout(mid);

    chkClick = new QCheckBox("Click-through", this);
    chkClick->setChecked(clickthrough);
    chkClick->setToolTip("Ignore mouse completely. Uncheck to drag the image.");
    root->addWidget(chkClick);

    chkHover = new QCheckBox("Hide on hover", this);
    chkHover->setChecked(hoverhide);
    chkHover->setToolTip("Hide the image while the cursor is over it.");
    root->addWidget(chkHover);

    lblSize->setText(QString("Size %1%").arg(pct));
    lblOpacity->setText(QString("Opacity %1%").arg(opacity));
    setAnchor(anchorIndexOf(anchor), false);
    updateFileLabel();

    // tray icon
    tray = new QSystemTrayIcon(icon, this);
    auto *menu = new QMenu(this);
    actShow = menu->addAction("Show controls");
    actVis = menu->addAction("Show overlay");
    actVis->setCheckable(true);
    actVis->setChecked(visible);
    actClick = menu->addAction("Click-through");
    actClick->setCheckable(true);
    actClick->setChecked(clickthrough);
    menu->addSeparator();
    QAction *actQuit = menu->addAction("Quit");
    tray->setContextMenu(menu);
    tray->setToolTip("gifdesktop");
    connect(actShow, &QAction::triggered, this, [this] { showControls(); });
    connect(actQuit, &QAction::triggered, this, [this] { quit(); });
    connect(tray, &QSystemTrayIcon::activated, this,
            [this](QSystemTrayIcon::ActivationReason r) {
                if (r == QSystemTrayIcon::Trigger)
                    showControls();
            });
    tray->show();

    // signals
    connect(btnPick, &QPushButton::clicked, this, [this] {
        QString dir = file.isEmpty() ? QDir::homePath() + "/Pictures"
                                     : QFileInfo(file).absolutePath();
        QString f = QFileDialog::getOpenFileName(
            this, "Choose image", dir,
            "Images (*.gif *.png *.jpg *.jpeg *.jfif *.bmp *.webp *.tga *.tif *.tiff "
            "*.avif *.heic *.heif *.jxl *.ico *.qoi *.psd *.ppm *.pgm *.pbm *.hdr "
            "*.pcx *.xcf *.ani);;All files (*)");
        if (f.isEmpty())
            return;
        QString target = prepareFile(f);
        if (target.isEmpty())
            return;
        file = f;
        errorMsg.clear();
        updateFileLabel();
        send("file " + target);
        save();
    });
    connect(slSize, &QSlider::valueChanged, this, [this](int v) {
        pct = kSizes[v & 3];
        lblSize->setText(QString("Size %1%").arg(pct));
        send(QString("pct %1").arg(pct));
        save();
    });
    connect(slOpacity, &QSlider::valueChanged, this, [this](int v) {
        opacity = v;
        lblOpacity->setText(QString("Opacity %1%").arg(opacity));
        send(QString("opacity %1").arg(QString::number(opacity / 100.0, 'f', 2)));
        save();
    });
    connect(anchorGroup, &QButtonGroup::idClicked, this, [this](int id) {
        anchor = kAnchors[id];
        mx = my = 0; /* snap flush to the chosen edge */
        send("anchor " + anchor);
        send("margin 0 0");
        save();
    });
    connect(chkClick, &QCheckBox::toggled, this, [this](bool on) {
        clickthrough = on;
        if (actClick)
            actClick->setChecked(on);
        send(QString("clickthrough %1").arg(on ? 1 : 0));
        save();
    });
    connect(chkHover, &QCheckBox::toggled, this, [this](bool on) {
        hoverhide = on;
        send(QString("hoverhide %1").arg(on ? 1 : 0));
        if (on && ptrValid)
            send(QString("ptr %1 %2").arg(ptrX).arg(ptrY));
        save();
    });
    connect(actClick, &QAction::triggered, this,
            [this](bool on) { chkClick->setChecked(on); });
    connect(actVis, &QAction::triggered, this, [this](bool on) {
        visible = on;
        send(QString("visible %1").arg(on ? 1 : 0));
        save();
    });

    setupPointerHelper();

    // spawn overlay child
    proc = new QProcess(this);
    proc->setProcessChannelMode(QProcess::ForwardedErrorChannel);
    connect(proc, &QProcess::readyReadStandardOutput, this,
            &Panel::onOverlayOutput);
    connect(proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
            this, [this](int code, QProcess::ExitStatus) {
                if (!quitting)
                    QTimer::singleShot(0, this, [this, code] {
                        fprintf(stderr, "gifdesktop: overlay exited (%d)\n", code);
                        qApp->quit();
                    });
            });
    proc->start(QCoreApplication::applicationFilePath(), {"--overlay"});
    if (!proc->waitForStarted(3000)) {
        fprintf(stderr, "gifdesktop: failed to start overlay\n");
        qApp->quit();
        return;
    }
    pushAll();
}

void Panel::send(const QString &line)
{
    if (proc && proc->state() == QProcess::Running) {
        proc->write(line.toUtf8());
        proc->write("\n");
    }
}

void Panel::onPointerMove(int x, int y)
{
    ptrX = x;
    ptrY = y;
    ptrValid = true;
    if (hoverhide)
        send(QString("ptr %1 %2").arg(x).arg(y));
}

void Panel::unloadKwinScript()
{
    if (!kwinScriptLoaded)
        return;
    kwinScriptLoaded = false;
    QDBusMessage m = QDBusMessage::createMethodCall(
        "org.kde.KWin", "/Scripting", "org.kde.kwin.Scripting", "unloadScript");
    m << QStringLiteral("gifdesktop-pointer");
    QDBusConnection::sessionBus().call(m, QDBus::Block, 1000);
}

void Panel::setupPointerHelper()
{
    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.isConnected()) {
        if (getenv("GIFDESKTOP_DEBUG"))
            fprintf(stderr, "gifdesktop: no D-Bus session, hover uses X11 fallback\n");
        return;
    }
    auto *svc = new PointerService([this](int x, int y) { onPointerMove(x, y); }, this);
    bus.registerService("org.gifdesktop.Pointer");
    bus.registerVirtualObject("/Pointer", svc);

    // KWin script: read the real compositor pointer and push it to us.
    // Wayland itself gives clients no global pointer position.
    QString dir = QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
    QDir().mkpath(dir);
    QString path = dir + "/pointer.js";
    QFile f(path);
    const char *js =
        "var gfdLastX = -99999, gfdLastY = -99999;\n"
        "function gfdSend() {\n"
        "    var p = workspace.cursorPos;\n"
        "    if (p.x === gfdLastX && p.y === gfdLastY) return;\n"
        "    gfdLastX = p.x; gfdLastY = p.y;\n"
        "    callDBus('org.gifdesktop.Pointer', '/Pointer',\n"
        "             'org.gifdesktop.Pointer', 'Move', p.x, p.y);\n"
        "}\n"
        "if (workspace.cursorPosChanged) workspace.cursorPosChanged.connect(gfdSend);\n"
        "gfdSend();\n";
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate) ||
        f.write(js) <= 0) {
        if (getenv("GIFDESKTOP_DEBUG"))
            fprintf(stderr, "gifdesktop: cannot write pointer script\n");
        return;
    }
    f.close();

    auto call = [&bus](const QString &path_, const QString &iface,
                       const QString &method, const QVariantList &args) {
        QDBusMessage m = QDBusMessage::createMethodCall("org.kde.KWin", path_, iface, method);
        m.setArguments(args);
        return bus.call(m, QDBus::Block, 1500);
    };
    // clean up any stale script from a previous crashed run
    call("/Scripting", "org.kde.kwin.Scripting", "isScriptLoaded",
         {QStringLiteral("gifdesktop-pointer")});
    call("/Scripting", "org.kde.kwin.Scripting", "unloadScript",
         {QStringLiteral("gifdesktop-pointer")});

    QDBusMessage r = call("/Scripting", "org.kde.kwin.Scripting", "loadScript",
                          {path, QStringLiteral("gifdesktop-pointer")});
    if (r.type() == QDBusMessage::ReplyMessage && !r.arguments().isEmpty()) {
        QString scriptObj = QString("/Scripting/Script%1").arg(r.arguments().at(0).toInt());
        QDBusMessage rr = call(scriptObj, "org.kde.kwin.Script", "run", {});
        kwinScriptLoaded = rr.type() == QDBusMessage::ReplyMessage;
    }
    if (getenv("GIFDESKTOP_DEBUG"))
        fprintf(stderr, "gifdesktop: kwin pointer script %s\n",
                kwinScriptLoaded ? "loaded" : "unavailable (X11 fallback)");
}

QString Panel::prepareFile(const QString &path)
{
    static const QStringList native = {
        "gif", "png", "jpg", "jpeg", "bmp", "tga", "psd", "hdr",
        "ppm", "pgm", "pbm", "pnm", "pic", "webp"
    };
    if (QFileInfo(path).suffix().toLower() != "ani" &&
        native.contains(QFileInfo(path).suffix().toLower()))
        return path;
    /* formats the overlay can't decode natively: decode with Qt's plugins
     * and hand the overlay a converted PNG */
    QImageReader r(path);
    r.setAutoTransform(true);
    QImage img = r.read();
    if (img.isNull()) {
        errorMsg = QString("Cannot load %1: %2")
                       .arg(QFileInfo(path).fileName(), r.errorString());
        updateFileLabel();
        return QString();
    }
    QString dir = QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
    QDir().mkpath(dir);
    QString out = dir + "/converted.png";
    if (!img.save(out, "PNG")) {
        errorMsg = QString("Cannot convert %1").arg(QFileInfo(path).fileName());
        updateFileLabel();
        return QString();
    }
    return out;
}

void Panel::pushAll()
{
    if (!file.isEmpty()) {
        QString target = prepareFile(file);
        if (!target.isEmpty())
            send("file " + target);
    }
    send(QString("pct %1").arg(pct));
    send(QString("opacity %1").arg(QString::number(opacity / 100.0, 'f', 2)));
    send("anchor " + anchor);
    send(QString("margin %1 %2").arg(mx).arg(my));
    send(QString("clickthrough %1").arg(clickthrough ? 1 : 0));
    send(QString("hoverhide %1").arg(hoverhide ? 1 : 0));
    send(QString("visible %1").arg(visible ? 1 : 0));
    if (ptrValid)
        send(QString("ptr %1 %2").arg(ptrX).arg(ptrY));
}

void Panel::onOverlayOutput()
{
    while (proc && proc->canReadLine()) {
        QString line = QString::fromUtf8(proc->readLine()).trimmed();
        if (line.startsWith("margin ")) {
            QStringList p = line.split(' ', Qt::SkipEmptyParts);
            if (p.size() >= 3) {
                mx = p[1].toInt();
                my = p[2].toInt();
                save();
            }
        } else if (line.startsWith("image ")) {
            if (!errorMsg.isEmpty()) {
                errorMsg.clear();
                updateFileLabel();
            }
        } else if (line.startsWith("error ")) {
            errorMsg = line.mid(6).trimmed();
            updateFileLabel();
        } else if (line.startsWith("anchor ")) {
            QString name = line.mid(7).trimmed();
            int idx = anchorIndexOf(name);
            if (idx >= 0 && name != anchor) {
                anchor = name;
                setAnchor(idx, false);
                save();
            }
        }
    }
}

void Panel::setAnchor(int idx, bool notify)
{
    if (idx < 0 || idx > 8)
        return;
    if (auto *b = anchorGroup->button(idx))
        b->setChecked(true);
    if (notify)
        send("anchor " + anchor);
}

void Panel::updateFileLabel()
{
    if (file.isEmpty()) {
        lblFile->setText("(no image)");
        lblFile->setToolTip("");
        lblFile->setStyleSheet("color: palette(mid);");
    } else if (!errorMsg.isEmpty()) {
        lblFile->setText("\u26a0 " + lblFile->fontMetrics().elidedText(
            QFileInfo(file).fileName(), Qt::ElideMiddle, 160));
        lblFile->setToolTip(errorMsg);
        lblFile->setStyleSheet("color: #d66;");
    } else {
        lblFile->setText(lblFile->fontMetrics().elidedText(
            QFileInfo(file).fileName(), Qt::ElideMiddle, 175));
        lblFile->setToolTip(file);
        lblFile->setStyleSheet("color: palette(mid);");
    }
}

void Panel::save()
{
    settings->setValue("file", file);
    settings->setValue("pct", pct);
    settings->setValue("opacity", opacity);
    settings->setValue("anchor", anchor);
    settings->setValue("mx", mx);
    settings->setValue("my", my);
    settings->setValue("clickthrough", clickthrough);
    settings->setValue("visible", visible);
    settings->setValue("hoverhide", hoverhide);
    settings->sync();
}

void Panel::closeEvent(QCloseEvent *e)
{
    if (tray && tray->isVisible() && !quitting) {
        hide();
        e->ignore();
    } else {
        e->accept();
        quit();
    }
}

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++)
        if (strcmp(argv[i], "--overlay") == 0)
            return overlay_main(argc, argv);

    QApplication app(argc, argv);
    app.setApplicationName("gifdesktop");
    app.setDesktopFileName("gifdesktop");
    app.setQuitOnLastWindowClosed(false);

    QString initialFile;
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] != '-') {
            initialFile = QString::fromLocal8Bit(argv[i]);
            break;
        }
    }

    Panel p(initialFile);
    p.show();
    return app.exec();
}
