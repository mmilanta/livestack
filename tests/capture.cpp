#define CAPTURE_TEST
#include "../capture.cpp"
#include <QtTest/QTest>

using namespace capture;

#define CHECK(test) do { if (!(test)) qFatal("Failed at line %d: %s", __LINE__, #test); } while (0)

static void shot(QWidget *widget, QString name) {
    auto output = qEnvironmentVariable("CAPTURE_SCREENSHOTS");
    if (!output.isEmpty()) CHECK(widget->grab().save(output + "/" + name + ".png"));
}

static void waitUntil(std::function<bool()> done) {
    CHECK(QTest::qWaitFor(done, 4000));
}

// A shortcut may animate the button before Qt enters the modal event loop.
// Drive the dialog once the window manager has actually given it focus.
static void testDialog(QWidget &window, Qt::Key key, Qt::KeyboardModifiers modifiers,
                       std::function<void(QWidget *)> interact) {
    QTimer poll;
    QObject::connect(&poll, &QTimer::timeout, [&] {
        auto *dialog = QApplication::activeModalWidget();
        if (!dialog || !dialog->isActiveWindow() || !dialog->focusWidget()) return;
        poll.stop();
        interact(dialog);
    });
    poll.start(20);
    QTest::keyClick(&window, key, modifiers);
    waitUntil([&]{ return !poll.isActive(); });
    window.activateWindow();
    waitUntil([&]{ return window.isActiveWindow(); });
}

int main(int argc, char **argv) {
    QTemporaryDir tmp;
    CHECK(tmp.isValid());
    qputenv("XDG_CONFIG_HOME", tmp.path().toUtf8());
    qputenv("HOME", tmp.path().toUtf8());
    qputenv("PATH", tmp.path().toUtf8() + ":/usr/bin:/bin");
    QApplication app(argc, argv);
    setupTheme();
    if (qEnvironmentVariableIsSet("CAPTURE_THEME")) applyTheme(qEnvironmentVariable("CAPTURE_THEME"));
    QSettings::setDefaultFormat(QSettings::IniFormat);

    QString root = tmp.filePath("session 100%");
    CHECK(destination(root, "m31/lights", true) == root + "/m31/lights");
    const QDateTime instant(QDate(2026, 12, 29), QTime(0, 40, 15, 237));
    CHECK(frameStamp(QDir(root), instant) == "20261229_004015_237");
    QFile existing(root + "/20261229_004015_237.nef");
    CHECK(existing.open(QIODevice::WriteOnly));
    CHECK(frameStamp(QDir(root), instant) == "20261229_004015_238");
    const QRegularExpression timestamp(R"(^[0-9]{8}_[0-9]{6}_[0-9]{3}\.(nef|png)$)");
    CHECK(destination(root, "../other", true).isEmpty());
    CHECK(destination(root, "/foo", true).isEmpty());
    CHECK(QFile::link(tmp.path(), root + "/outside"));
    CHECK(destination(root, "outside/write", true).isEmpty());
    CHECK(!QFileInfo::exists(tmp.filePath("write")));
    CHECK(devices("Model   Port\n---\nNikon DSLR   usb:001,004\nCanon EOS  usb:002,003").size() == 2);
    QFile fake(tmp.filePath("gphoto2"));
    CHECK(fake.open(QIODevice::WriteOnly));
    fake.write(R"SH(#!/bin/sh
echo "$@" >> "$HOME/commands"
case "$*" in
*--auto-detect*)
    echo "Model             Port"
    echo "------------------------"
    if [ -f "$HOME/online" ]; then echo "Nikon D810         usb:001,003"; fi ;;
*--list-all-config*)
    cat <<'ENDCONFIG'
/main/status/batterylevel
Label: Battery level
Readonly: 1
Type: TEXT
Current: 91%
END
/main/status/serialnumber
Label: Serial number
Readonly: 1
Type: TEXT
Current: 1234567
END
/main/actions/bulb
Label: Bulb
Readonly: 0
Type: TOGGLE
Current: 0
END
/main/capturesettings/shutterspeed2
Label: Shutter speed
Readonly: 0
Type: RADIO
Current: 1/2
Choice: 0 1/2
Choice: 1 30
Choice: 2 Bulb
END
/main/capturesettings/f-number
Label: F-Number
Readonly: 0
Type: RADIO
Current: f/2.2
Choice: 0 f/2.2
Choice: 1 f/4
END
/main/imgsettings/iso
Label: ISO
Readonly: 0
Type: RADIO
Current: 3200
Choice: 0 800
Choice: 1 3200
END
/main/imgsettings/imagequality
Label: Image Quality
Readonly: 0
Type: RADIO
Current: NEF (Raw)
Choice: 0 NEF (Raw)
Choice: 1 JPEG
END
/main/capturesettings/expprogram
Label: Exposure program
Readonly: 0
Type: RADIO
Current: M
Choice: 0 M
END
/main/capturesettings/longexpnr
Label: Long exposure noise reduction
Readonly: 0
Type: TOGGLE
Current: 0
END
/main/settings/comment
Label: Image comment
Readonly: 0
Type: TEXT
Current: Test
END
ENDCONFIG
    ;;
*--capture-image-and-download*)
    while [ "$1" != "--filename" ]; do shift; done
    if [ -f "$HOME/collision" ]; then
        echo original > "../${2%.%C}.nef"
        echo jpeg > "${2%.%C}.jpg"
    fi
    sleep 0.25
    if [ ! -f "$HOME/empty" ]; then echo data > "${2%.%C}.nef"; fi ;;
esac
)SH");
    fake.close();
    CHECK(fake.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
    QFile online(tmp.filePath("online"));
    Window w(root);
    w.show();
    auto *status = w.findChild<QLabel *>("status");
    auto *start = w.findChild<QPushButton *>("start");
    auto *stop = w.findChild<QPushButton *>("stop");
    auto *preset = w.findChild<QComboBox *>("presets");
    auto *folder = w.findChild<QLineEdit *>("folder");
    auto *frames = w.findChild<QSpinBox *>("frames");
    auto *interval = w.findChild<QSpinBox *>("interval");
    waitUntil([&]{ return status->text().contains("Offline"); });
    CHECK(!start->isEnabled());
    shot(&w, "offline");
    testDialog(w, Qt::Key_F1, Qt::NoModifier, [&](QWidget *dialog) {
        shot(dialog, "keys");
        QTest::keyClick(dialog, Qt::Key_Escape);
    });
    CHECK(online.open(QIODevice::WriteOnly));
    QTest::keyClick(&w, Qt::Key_F5);
    waitUntil([&]{ return start->isEnabled(); });
    QTest::keyClick(&w, Qt::Key_D, Qt::AltModifier);
    CHECK(folder->hasFocus());
    folder->selectAll();
    QTest::keyClicks(folder, "target folder");
    CHECK(folder->text() == "target folder");
    preset->setFocus();
    QTest::keyClick(preset, Qt::Key_Down);
    QTest::keyClick(preset, Qt::Key_Down);
    CHECK(folder->text() == "lights" && frames->value() == 120);
    CHECK(w.findChild<QComboBox *>("shutterspeed2")->currentText() == "30");
    CHECK(interval->value() == 35);
    QTest::keyClick(preset, Qt::Key_Down);
    CHECK(folder->text() == "darks" && interval->value() == 35);
    CHECK(w.findChild<QComboBox *>("shutterspeed2")->currentText() == "30");
    QTest::keyClick(preset, Qt::Key_Up);
    CHECK(w.findChild<QComboBox *>("iso")->currentText() == "800");
    CHECK(w.findChild<QLineEdit *>("root")->text() == root);
    shot(&w, "ready");
    const auto normalSize = w.size();
    CHECK(!w.findChild<QSpinBox *>("bulb")->isVisible());
    CHECK(w.findChild<QComboBox *>("iso")->width() < preset->width());
    w.resize(1200, 800);
    shot(&w, "tiled");
    w.resize(normalSize);
    auto *iso = w.findChild<QComboBox *>("iso");
    iso->setFocus();
    QTest::keyClick(iso, Qt::Key_Tab);
    CHECK(frames->hasFocus());
    QTest::keyClick(frames, Qt::Key_Tab);
    CHECK(interval->hasFocus());

    testDialog(w, Qt::Key_Comma, Qt::ControlModifier, [&](QWidget *dialog) {
        shot(dialog, "settings");
        auto *table = dialog->findChild<QTableWidget *>();
        int row = table->findItems("Bulb", Qt::MatchExactly).first()->row();
        CHECK(!table->cellWidget(row, 1));
        auto *filter = dialog->findChild<QLineEdit *>();
        QTest::keyClicks(filter, "comment");
        CHECK(table->isRowHidden(row));
        row = table->findItems("Image comment", Qt::MatchExactly).first()->row();
        QTest::keyClick(filter, Qt::Key_Down);
        auto *editor = table->cellWidget(row, 1);
        CHECK(editor->hasFocus());
        QTest::keyClick(editor, Qt::Key_A, Qt::ControlModifier);
        QTest::keyClicks(editor, "M 31");
        QTest::keyClick(dialog, Qt::Key_Return, Qt::ControlModifier);
    });
    frames->setValue(2);
    interval->setValue(0);
    testDialog(w, Qt::Key_S, Qt::ControlModifier, [&](QWidget *dialog) {
        dialog->findChild<QLineEdit *>()->setText("Custom");
        dialog->findChild<QCheckBox *>()->setChecked(false);
        shot(dialog, "preset");
        QTest::keyClick(dialog, Qt::Key_Return);
    });
    CHECK(preset->currentText() == "Custom");
    folder->setText("orion");
    QTest::keyClick(preset, Qt::Key_Home);
    QTest::keyClick(preset, Qt::Key_End);
    CHECK(folder->text() == "orion" && frames->value() == 2);
    QTest::keyClick(&w, Qt::Key_Return, Qt::ControlModifier);
    waitUntil([&]{ return status->text().contains("Capturing #2"); });
    shot(&w, "active");
    waitUntil([&]{ return status->text().contains("Complete"); });
    CHECK(QDir(root + "/orion").entryList({"*.nef"}, QDir::Files).size() == 2);
    for (const auto &name : QDir(root + "/orion").entryList(QDir::Files))
        CHECK(timestamp.match(name).hasMatch());
    QFile log(tmp.filePath("commands"));
    CHECK(log.open(QIODevice::ReadOnly));
    auto args = log.readAll();
    CHECK(args.contains("/main/imgsettings/iso=800"));
    CHECK(args.contains("/main/capturesettings/shutterspeed2=30"));
    CHECK(args.contains("/main/settings/comment=M 31"));
    CHECK(args.contains("--port usb:001,003"));
    CHECK(args.contains("--skip-existing"));
    CHECK(!args.contains("--force-overwrite"));
    CHECK(!args.contains("/main/actions"));
    auto checkReady = [&](const QString &target) {
        CHECK(status->text().contains("Ready"));
        CHECK(w.findChild<QProgressBar *>()->value() < 0);
        CHECK(w.findChild<QLabel *>("result")->text().endsWith(target));
    };
    CHECK(status->text().contains("2 saved"));
    QTest::keyClick(preset, Qt::Key_Home);
    checkReady("orion");
    QTest::keyClick(preset, Qt::Key_Down);
    checkReady("stream");
    QTest::keyClick(preset, Qt::Key_End);
    folder->setText("orion");
    frames->setValue(0);
    interval->setValue(10);
    QTest::mouseClick(start, Qt::LeftButton);
    waitUntil([&]{ return status->text().contains("Next shot"); });
    QTest::keyClick(&w, Qt::Key_Escape);
    waitUntil([&]{ return status->text().contains("Stopped"); });
    folder->setText("next-target");
    checkReady("next-target");
    folder->setText("orion");
    QTest::mouseClick(start, Qt::LeftButton);
    waitUntil([&]{ return status->text().contains("Capturing"); });
    QTest::mouseClick(stop, Qt::LeftButton);
    waitUntil([&]{ return status->text().contains("Stopped"); });
    CHECK(QDir(root + "/orion").entryList({"*.nef"}, QDir::Files).size() == 4);
    w.findChild<QLineEdit *>("root")->setText(tmp.path());
    checkReady("orion");
    w.findChild<QLineEdit *>("root")->setText(root);
    w.close();
    Window restored("");
    restored.show();
    waitUntil([&]{ return restored.findChild<QPushButton *>("start")->isEnabled(); });
    CHECK(restored.findChild<QComboBox *>("presets")->findText("Custom") >= 0);
    CHECK(restored.findChild<QLineEdit *>("root")->text() == root);
    auto *shutter = restored.findChild<QComboBox *>("shutterspeed2");
    QFile collision(tmp.filePath("collision"));
    CHECK(collision.open(QIODevice::WriteOnly));
    restored.findChild<QLineEdit *>("folder")->setText("collision-test");
    shutter->setCurrentText("Bulb");
    CHECK(restored.findChild<QSpinBox *>("bulb")->isVisible());
    shot(&restored, "bulb");
    restored.findChild<QPushButton *>("start")->click();
    waitUntil([&]{ return restored.findChild<QLabel *>("status")->text().contains("Complete"); });
    CHECK(log.readAll().contains("--bulb 60"));
    QDir pair(root + "/collision-test");
    const auto nefs = pair.entryList({"*.nef"}, QDir::Files, QDir::Name);
    CHECK(nefs.size() == 2);
    QFile original(pair.filePath(nefs[0]));
    CHECK(original.open(QIODevice::ReadOnly) && original.readAll() == "original\n");
    CHECK(pair.exists(QFileInfo(nefs[1]).baseName() + ".jpg"));
    CHECK(pair.entryList(QDir::Dirs | QDir::Hidden | QDir::NoDotAndDotDot).isEmpty());
    collision.close();
    CHECK(collision.remove());
    restored.close();

    QFile empty(tmp.filePath("empty"));
    CHECK(empty.open(QIODevice::WriteOnly));
    Window failed(root);
    failed.show();
    auto *shoot = failed.findChild<QPushButton *>("start");
    waitUntil([&]{ return shoot->isEnabled(); });
    QTimer inspectError;
    QObject::connect(&inspectError, &QTimer::timeout, [&] {
        auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
        if (!box) return;
        CHECK(box->text().contains("No complete image"));
        box->accept();
        inspectError.stop();
    });
    inspectError.start(50);
    shoot->click();
    waitUntil([&]{ return !inspectError.isActive(); });
    CHECK(!shoot->isEnabled());
    CHECK(failed.findChild<QLabel *>("status")->text().contains("failed"));
    failed.close();
    log.readAll();
    Window demo("", true);
    demo.show();
    auto *demoStart = demo.findChild<QPushButton *>("start");
    waitUntil([&]{ return demoStart->isEnabled(); });
    CHECK(demo.findChild<QComboBox *>("presets")->findText("Custom") == -1);
    CHECK(demo.findChild<QLineEdit *>("root")->text() == "~/Pictures/LiveCapture Demo");
    shot(&demo, "demo");
    auto *preview = demo.findChild<QWidget *>("preview");
    auto *caption = demo.findChild<QLabel *>("frameTitle");
    auto *view = demo.findChild<QGraphicsView *>("frameView");
    auto compact = demo.size();
    CHECK(preview && !preview->isVisible());
    demo.resize(1440, 900);
    waitUntil([&]{ return view->isVisible() && caption->text() == "Demo preview"; });
    CHECK(preview->width() > 800);
    shot(&demo, "wide");
    demo.findChild<QComboBox *>("iso")->setCurrentText("800");
    demoStart->click();
    waitUntil([&]{ return demo.findChild<QLabel *>("status")->text().contains("Complete"); });
    QDir stream(tmp.filePath("Pictures/LiveCapture Demo/stream"));
    auto pngs = stream.entryList({"*.png"}, QDir::Files);
    CHECK(pngs.size() == 1);
    CHECK(timestamp.match(pngs.first()).hasMatch());
    QImage sample(stream.filePath(pngs.first()));
    CHECK(!sample.isNull() && sample.text("iso") == "800");
    waitUntil([&]{ return caption->text() == pngs.first(); });
    CHECK(log.readAll().isEmpty());
    demoStart->click();
    waitUntil([&]{ return caption->text() != pngs.first() && caption->text().endsWith(".png"); });
    const auto second = caption->text();
    QTest::keyClick(&demo, Qt::Key_Left, Qt::AltModifier);
    waitUntil([&]{ return caption->text() == pngs.first(); });
    QTest::keyClick(&demo, Qt::Key_End, Qt::AltModifier);
    waitUntil([&]{ return caption->text() == second; });
    demo.resize(720, 960);
    waitUntil([&]{ return view->height() > 300 && preview->width() == demo.width(); });
    shot(&demo, "tall");
    demo.findChild<QLineEdit *>("folder")->setText("new");
    waitUntil([&]{ return caption->text() == "Demo preview"; });
    demo.resize(compact);
    CHECK(!preview->isVisible());
    QTest::keyClick(&demo, Qt::Key_F11);
    waitUntil([&]{ return demo.isFullScreen() && preview->isVisible(); });
    QTest::keyClick(&demo, Qt::Key_F11);
    waitUntil([&]{ return !demo.isFullScreen(); });
    if (qEnvironmentVariableIsSet("CAPTURE_TEST_NEF")) {
        const auto nef = qEnvironmentVariable("CAPTURE_TEST_NEF");
        CHECK(!readPreview(nef).isNull());
    }
    qInfo("Capture tests passed");
}
