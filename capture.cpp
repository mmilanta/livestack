#include "camera.hpp"
#include "capture_preview.hpp"
#include "capture_theme.hpp"

#include <QCheckBox>
#include <QCloseEvent>
#include <QMessageBox>
#include <QProgressBar>
#include <QSettings>
#include <cstdio>

namespace capture {

class Window : public QWidget {
    const bool demo;
    Camera camera;
    QBoxLayout *outer = new QBoxLayout(QBoxLayout::LeftToRight, this);
    QWidget *panel = new QWidget;
    Preview *preview = new Preview(demo);
    QSettings prefs;
    QMap<QString, Preset> presets = defaults();
    QVariantMap custom, values;
    Config config;
    QList<Device> cameras;

    QLabel *model = label("Scanning…", "heading"), *details = label("", "hint");
    QComboBox *device = new Choice, *preset = new Choice;
    QPushButton *scan = new QPushButton("Rescan"), *all = new QPushButton("Settings…");
    QWidget *form = new QWidget;
    QMap<QString, QComboBox *> controls;
    QSpinBox *frames = new QSpinBox, *interval = new QSpinBox, *bulb = new QSpinBox;
    QLineEdit *root = new QLineEdit, *folder = new QLineEdit;
    QLabel *bulbLabel = nullptr, *state = label("Idle"), *file = label("", "hint");
    QProgressBar *bar = new QProgressBar;
    QPushButton *start = new QPushButton("Start  Ctrl+Enter"), *stop = new QPushButton("Stop  Esc");
    QPushButton *remove = new QPushButton("Delete");
    bool connected = false, closing = false;
    int saved = 0;
    bool showingPath = true;

    static QLabel *buddy(const QString &title, QWidget *target) {
        auto *l = label(title, "hint");
        l->setBuddy(target);
        return l;
    }

    void showBulb(const QString &shutter) {
        const bool active = shutter.compare("bulb", Qt::CaseInsensitive) == 0;
        bulbLabel->setVisible(active);
        bulb->setVisible(active);
    }

    void updatePath() {
        auto dest = destination(root->text(), folder->text());
        preview->setDirectory(dest);
        root->setToolTip(dest);
        folder->setToolTip(dest);
        if (camera.busy()) return;
        showingPath = true;
        file->setText(dest.isEmpty() ? "Use a root and a relative subfolder without .." :
                      file->fontMetrics().elidedText(dest, Qt::ElideMiddle, qMax(150, file->width())));
        file->setToolTip(dest);
    }

    void resetResult() {
        if (camera.busy()) return;
        saved = 0;
        bar->setRange(0, 1);
        bar->reset();
        if (connected) {
            state->setText("● Ready");
            setRole(state, "live");
        }
        updatePath();
    }

    void refreshControls() {
        for (const auto &field : fields) {
            QString key = field.id();
            auto *combo = controls[key];
            QSignalBlocker block(combo);
            auto s = config.value(key);
            combo->clear();
            QString current = display(s, values.value(key, s.value).toString());
            combo->setEditable(options(s).isEmpty() && (!connected || s.writable()));
            combo->addItems(options(s));
            if (!current.isEmpty() && combo->findText(current) < 0) combo->addItem(current);
            combo->setCurrentIndex(combo->findText(current));
            combo->setPlaceholderText("—");
            if (combo->lineEdit()) combo->lineEdit()->setPlaceholderText("—");
            combo->setEnabled(!connected || s.writable());
            combo->setToolTip(QString(field.label).remove('&') + "  " + current + "\n" + s.path);
        }
        showBulb(controls["shutterspeed2"]->currentText());
        remove->setVisible(custom.contains(preset->currentText()));
        int extra = 0;
        for (const auto &key : values.keys()) if (key.startsWith('/')) ++extra;
        all->setText(extra ? QString("Settings +%1").arg(extra) : "Settings…");
    }

    void loadPreset() {
        auto data = presets.value(preset->currentText());
        values = data.values;
        if (data.includeFolder) folder->setText(data.folder);
        frames->setValue(data.frames);
        interval->setValue(data.interval);
        bulb->setValue(data.bulb);
        refreshControls();
        resetResult();
    }

    Preset current() const {
        return {values, folder->text(), frames->value(), interval->value(), bulb->value(), true};
    }

    void savePreset() {
        QDialog dialog(this);
        dialog.setWindowTitle("Save preset");
        auto *layout = new QVBoxLayout(&dialog);
        auto *name = new QLineEdit;
        if (custom.contains(preset->currentText())) name->setText(preset->currentText());
        name->selectAll();
        name->setPlaceholderText("Preset name");
        layout->addWidget(name);
        auto *include = new QCheckBox("Include subfolder");
        include->setChecked(presets.value(name->text()).includeFolder || name->text().isEmpty());
        layout->addWidget(include);
        layout->addWidget(label("Saves exposure, edited settings and sequence.", "hint"));
        auto *ok = buttons(dialog, "Save");
        layout->addWidget(ok);
        auto validate = [&]{
            QString text = name->text().trimmed();
            bool exists = custom.contains(text);
            auto *button = ok->button(QDialogButtonBox::Ok);
            button->setEnabled(!text.isEmpty() && (exists || preset->findText(text) < 0));
            button->setText(exists ? "Replace" : "Save");
        };
        connect(name, &QLineEdit::textChanged, &dialog, validate);
        validate();
        if (dialog.exec() != QDialog::Accepted) return;
        auto data = current();
        data.includeFolder = include->isChecked();
        for (const auto &field : fields) {
            QString key = field.id();
            if (!controls[key]->currentText().isEmpty() && controls[key]->isEnabled())
                data.values[key] = controls[key]->currentText();
        }
        QString key = name->text().trimmed();
        if (!custom.contains(key)) preset->addItem(key);
        presets[key] = data;
        custom[key] = data.serialize();
        prefs.setValue("presets", custom);
        preset->setCurrentText(key);
        refreshControls();
        resetResult();
    }

    void deletePreset() {
        QString key = preset->currentText();
        if (!custom.contains(key)) return;
        if (QMessageBox::question(this, "Delete preset", "Delete “" + key + "”?",
                QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes) return;
        custom.remove(key);
        presets.remove(key);
        prefs.setValue("presets", custom);
        preset->removeItem(preset->currentIndex());
        preset->setCurrentIndex(0);
        loadPreset();
    }

    void enableActions() {
        bool idle = !camera.busy();
        device->setEnabled(idle);
        scan->setEnabled(idle);
        all->setEnabled(idle && connected);
        start->setEnabled(idle && connected);
        form->setEnabled(!camera.capturing());
        stop->setVisible(camera.capturing());
        start->setVisible(!camera.capturing());
    }

    void rescan() {
        if (camera.busy()) return;
        connected = false;
        model->setText("Scanning…");
        details->setText("Looking for cameras");
        state->setText("Connecting…");
        setRole(state, "hint");
        file->clear();
        bar->reset();
        device->hide();
        model->show();
        config.clear();
        refreshControls();
        camera.scan();
        enableActions();
    }

    void inspect(int index) {
        if (index < 0 || camera.busy()) return;
        connected = false;
        config.clear();
        refreshControls();
        model->setText(cameras[index].model);
        details->setText("Reading settings…");
        camera.inspect(cameras[index]);
        enableActions();
    }

    void showDevice() {
        QStringList info{cameras[device->currentIndex()].port};
        if (demo) info = {"Simulated", "PNG", "1.2 s/shot"};
        for (const auto &s : std::as_const(config)) {
            if (s.name() == "batterylevel") info << "Battery " + s.value;
            if (s.name() == "serialnumber") info << "S/N " + s.value;
            if (s.name() == "cameraversion" || s.name() == "firmwareversion") info << "FW " + s.value;
        }
        details->setToolTip(info.join("\n"));
        details->setText(details->fontMetrics().elidedText(info.join(" · "), Qt::ElideRight, qMax(300, panel->width() - 36)));
        connected = true;
        refreshControls();
        enableActions();
        resetResult();
    }

    void begin() {
        if (!connected || camera.busy()) return;
        for (const auto &key : values.keys()) {
            if (!config.value(key).writable()) {
                QMessageBox::warning(this, "Unavailable setting",
                    "This camera cannot set " + key + ". Select Current camera or another preset.");
                return;
            }
        }
        showingPath = false;
        auto dir = destination(root->text(), folder->text(), true);
        if (dir.isEmpty() || !QFileInfo(dir).isWritable()) {
            state->setText("Check destination");
            setRole(state, "error");
            file->setText("Choose a writable root and a subfolder inside it.");
            return;
        }
        prefs.setValue("root", root->text());
        prefs.setValue("folder", folder->text());
        saved = 0;
        bar->setRange(0, frames->value());
        bar->setValue(0);
        stop->setEnabled(true);
        camera.start(current(), config, dir);
        enableActions();
        if (camera.capturing()) stop->setFocus();
    }

    void requestStop() {
        stop->setEnabled(false);
        camera.stop();
    }

    void setupCamera() {
        camera.detected = [this](QList<Device> list) {
            cameras = list;
            device->clear();
            for (const auto &d : list) device->addItem(d.model + "  " + d.port);
            if (list.isEmpty()) {
                model->setText("No camera detected");
                details->setText("Connect a USB camera, then press F5 to rescan.");
                state->setText("○ Offline");
                setRole(state, "hint");
                updatePath();
                enableActions();
                return;
            }
            device->setVisible(list.size() > 1);
            model->setVisible(list.size() == 1);
            inspect(0);
        };
        camera.inspected = [this](Config result) {
            config = result;
            showDevice();
        };
        camera.progress = [this](QString phase, QString last, int count) {
            if (count > saved) preview->downloaded();
            saved = count;
            bar->setValue(count);
            QString total = frames->value() ? "/" + QString::number(frames->value()) : "";
            state->setText(QString("● %1 · %2%3 saved").arg(phase).arg(count).arg(total));
            setRole(state, "live");
            file->setText(last.isEmpty() ? "Waiting for first download" : last);
        };
        camera.finished = [this](QString message, bool error) {
            if (frames->value() == 0) {
                bar->setRange(0, 1);
                bar->setValue(0);
            }
            if (error) {
                showingPath = false;
                connected = false;
                config.clear();
                refreshControls();
                model->setText("Camera unavailable");
                details->setText("Check the camera and settings, then press F5 to rescan.");
                state->setText("Operation failed");
                setRole(state, "error");
                file->setText(message.simplified().left(55));
                enableActions();
                closing = false;
                QMessageBox warning(QMessageBox::Warning, "LiveCapture", {}, QMessageBox::Ok, this);
                warning.setTextFormat(Qt::PlainText);
                warning.setText(message.left(2000));
                warning.exec();
                return;
            }
            for (auto it = values.begin(); it != values.end(); ++it)
                config[it.key()].value = it.value().toString();
            state->setText(QString("%1   ·   %2 saved").arg(message).arg(saved));
            if (!saved) file->clear();
            enableActions();
            if (closing) QTimer::singleShot(0, this, &QWidget::close);
        };
    }

    static QFrame *rule() {
        auto *line = new QFrame;
        line->setFrameShape(QFrame::HLine);
        return line;
    }

    void setupForm() {
        auto *layout = new QVBoxLayout(form);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(12);
        const int unit = qMax(9, fontMetrics().horizontalAdvance("0"));
        auto *presetsRow = new QHBoxLayout;
        presetsRow->setSpacing(6);
        preset->setObjectName("presets");
        preset->addItems({"Current camera", "Stream", "Lights", "Darks", "Biases", "Flats"});
        custom = prefs.value("presets").toMap();
        for (auto it = custom.begin(); it != custom.end(); ++it) {
            presets[it.key()] = Preset::load(it.value().toMap());
            preset->addItem(it.key());
        }
        preset->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        preset->setFixedWidth(14 * unit + 44);
        preset->setToolTip("Pick preset  Ctrl+P");
        presetsRow->addWidget(buddy("&Preset", preset));
        presetsRow->addWidget(preset);
        auto *save = new QPushButton("Save…");
        save->setToolTip("Save preset  Ctrl+S");
        presetsRow->addWidget(save);
        presetsRow->addWidget(remove);
        presetsRow->addStretch();
        presetsRow->addWidget(all);
        all->setToolTip("All camera settings  Ctrl+,");
        layout->addLayout(presetsRow);
        connect(preset, &QComboBox::activated, this, &Window::loadPreset);
        connect(save, &QPushButton::clicked, this, &Window::savePreset);
        connect(remove, &QPushButton::clicked, this, &Window::deletePreset);
        new QShortcut(QKeySequence("Ctrl+P"), form, [this]{ preset->setFocus(); preset->showPopup(); });
        save->setShortcut(QKeySequence::Save);

        new QShortcut(QKeySequence("Ctrl+,"), form, [this]{ all->click(); });
        connect(all, &QPushButton::clicked, this, [this]{
            if (editSettings(this, config, values)) refreshControls();
        });
        auto *primary = new QGridLayout;
        primary->setHorizontalSpacing(12);
        primary->setVerticalSpacing(4);
        auto *secondary = new QHBoxLayout;
        secondary->setSpacing(4);
        const int characters[] = {6, 6, 5, 3, 11, 4};
        for (int i = 0; i < fields.size(); ++i) {
            auto field = fields[i];
            auto *combo = new Choice;
            combo->setObjectName(field.id());
            combo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
            combo->setMinimumContentsLength(1);
            controls[field.id()] = combo;
            combo->setFixedWidth(unit * characters[i] + 36);
            if (i < 3) {
                primary->addWidget(buddy(field.label, combo), 0, i);
                primary->addWidget(combo, 1, i);
            } else {
                if (i > 3) secondary->addStretch();
                combo->setProperty("compact", true);
                auto *title = buddy(i == 5 ? "&NR" : field.label, combo);
                if (i == 5) title->setToolTip("Long exposure noise reduction");
                secondary->addWidget(title);
                secondary->addWidget(combo);
            }
            connect(combo, &QComboBox::currentTextChanged, this, [this, field, combo](QString text){
                if (text.isEmpty()) values.remove(field.id());
                else values[field.id()] = text;
                combo->setToolTip(text + "\n" + config.value(field.id()).path);
                if (field.id() == "shutterspeed2") showBulb(text);
            });
        }
        frames->setRange(0, 999999);
        frames->setValue(1);
        frames->setSpecialValueText("∞");
        frames->setToolTip("Set to 0 for continuous shooting");
        frames->setObjectName("frames");
        interval->setRange(0, 86400);
        interval->setSuffix(" s");
        interval->setToolTip("Time between shot starts. Zero shoots as fast as possible.");
        interval->setObjectName("interval");
        bulb->setRange(1, 86400);
        bulb->setValue(60);
        bulb->setSuffix(" s");
        bulb->setToolTip("Select Bulb as shutter speed to set a duration");
        auto add = [&](int col, QString title, QSpinBox *spin) {
            spin->setButtonSymbols(QAbstractSpinBox::PlusMinus);
            spin->setFixedWidth(unit * (col == 3 ? 6 : 7) + 31);
            primary->addWidget(buddy(title, spin), 0, col);
            primary->addWidget(spin, 1, col);
        };
        add(3, "&Frames", frames);
        add(4, "In&terval", interval);
        layout->addLayout(primary);
        layout->addLayout(secondary);
        auto *duration = new QHBoxLayout;
        bulb->setObjectName("bulb");
        bulb->setButtonSymbols(QAbstractSpinBox::PlusMinus);
        bulbLabel = buddy("&Bulb duration", bulb);
        duration->addWidget(bulbLabel);
        duration->addWidget(bulb);
        duration->addStretch();
        layout->addLayout(duration);
        layout->addWidget(rule());
        QWidget::setTabOrder(controls["iso"], frames);
        QWidget::setTabOrder(frames, interval);
        QWidget::setTabOrder(interval, controls["expprogram"]);
        QWidget::setTabOrder(controls["longexpnr"], bulb);
        auto *paths = new QGridLayout;
        auto addPath = [&](int row, QString title, QLineEdit *edit) {
            paths->addWidget(buddy(title, edit), row, 0);
            paths->addWidget(edit, row, 1);
            auto *browse = new QPushButton("…");
            browse->setFixedWidth(30);
            browse->setToolTip(row ? "Choose subfolder" : "Choose root folder");
            browse->setAccessibleName(browse->toolTip());
            paths->addWidget(browse, row, 2);
            connect(browse, &QPushButton::clicked, this, [=]{
                if (row && !QFileInfo(rootPath(root->text())).isDir()) {
                    QMessageBox::information(this, "Subfolder", "Type a subfolder name to create it with the root at capture.");
                    return;
                }
                pickDirectory(this, edit, row ? rootPath(root->text()) : QString());
            });
            connect(edit, &QLineEdit::textChanged, this, &Window::resetResult);
        };
        addPath(0, "&Root", root);
        addPath(1, "Subfol&der", folder);
        root->setObjectName("root");
        folder->setObjectName("folder");
        root->setText(prefs.value("root", demo ? "~/Pictures/LiveCapture Demo" : "~/Documents/astro").toString());
        folder->setText(prefs.value("folder", "stream").toString());
        folder->setPlaceholderText("Leave empty to use the root");
        layout->addLayout(paths);
        refreshControls();
    }

public:
    explicit Window(const QString &session, bool demoMode = false)
        : demo(demoMode), camera(demo), prefs("LiveStack", demo ? "LiveCaptureDemo" : "LiveCapture") {
        setWindowTitle(demo ? "LiveCapture — Demo" : "LiveCapture");
        ensurePolished();
        outer->setContentsMargins(0, 0, 0, 0);
        outer->setSpacing(0);
        preview->hide();
        outer->addWidget(preview, 1);
        panel->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
        auto *layout = new QVBoxLayout(panel);
        layout->setContentsMargins(18, 14, 18, 16);
        // Keep related controls together when the compositor tiles a large window.
        outer->addWidget(panel, 0, Qt::AlignCenter);
        auto *identity = new QVBoxLayout;
        identity->setSpacing(2);
        layout->setSpacing(12);
        auto *header = new QHBoxLayout;
        header->addWidget(model, 1);
        header->addWidget(device, 1);
        header->addWidget(scan);
        auto *full = new QPushButton("Full screen");
        full->setToolTip("Toggle full screen  F11");
        new QShortcut(QKeySequence("F11"), this, [full]{ full->click(); });
        connect(full, &QPushButton::clicked, this, [this, full, maximized = false]() mutable {
            if (isFullScreen()) {
                if (maximized) showMaximized();
                else showNormal();
            } else {
                maximized = isMaximized();
                showFullScreen();
            }
            full->setText(isFullScreen() ? "Restore" : "Full screen");
        });
        header->addWidget(full);
        scan->setToolTip("Rescan cameras  F5");
        auto *keys = new QPushButton("Keys F1");
        header->addWidget(keys);
        identity->addLayout(header);
        details->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        identity->addWidget(details);
        layout->addLayout(identity);
        layout->addWidget(rule());
        layout->addWidget(form);
        setupForm();
        if (!session.isEmpty()) root->setText(session);
        layout->addStretch();
        bar->setTextVisible(false);
        layout->addWidget(bar);
        auto *bottom = new QHBoxLayout;
        auto *status = new QVBoxLayout;
        state->setObjectName("status");
        state->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        file->setObjectName("result");
        file->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        status->setSpacing(2);
        file->setTextInteractionFlags(Qt::TextSelectableByMouse);
        status->addWidget(state);
        status->addWidget(file);
        bottom->addLayout(status, 1);
        start->setObjectName("start");
        stop->setObjectName("stop");
        bottom->addWidget(start);
        bottom->addWidget(stop);
        layout->addLayout(bottom);
        scan->setShortcut(QKeySequence("F5"));
        keys->setShortcut(QKeySequence("F1"));
        auto *shoot = new QShortcut(QKeySequence("Ctrl+Return"), this, [this]{ start->click(); });
        shoot->setKeys({QKeySequence("Ctrl+Return"), QKeySequence("Ctrl+Enter")});
        shoot->setAutoRepeat(false);
        new QShortcut(QKeySequence("Esc"), this, [this]{ if (camera.capturing()) requestStop(); });
        connect(scan, &QPushButton::clicked, this, &Window::rescan);
        connect(device, &QComboBox::activated, this, &Window::inspect);
        connect(keys, &QPushButton::clicked, this, [this]{ showKeys(this); });
        connect(start, &QPushButton::clicked, this, &Window::begin);
        connect(stop, &QPushButton::clicked, this, &Window::requestStop);
        new QShortcut(QKeySequence("Ctrl+?"), this, [this]{ showKeys(this); });
        new QShortcut(QKeySequence("Ctrl+Q"), this, [this]{ close(); });
        new QShortcut(QKeySequence("Ctrl+W"), this, [this]{ close(); });
        setupCamera();
        rescan();
        preset->setFocus();
        adjustSize();
    }

    void resizeEvent(QResizeEvent *) override {
        const QSize controls = panel->sizeHint();
        const bool wide = width() >= controls.width() + 380;
        const bool tall = height() >= controls.height() + 280;
        outer->setDirection(wide ? QBoxLayout::LeftToRight : QBoxLayout::TopToBottom);
        preview->setVisible(wide || tall);
        if (showingPath) updatePath();
    }
    void closeEvent(QCloseEvent *event) override {
        if (camera.capturing()) {
            closing = true;
            requestStop();
            event->ignore();
        } else {
            prefs.setValue("root", root->text());
            prefs.setValue("folder", folder->text());
        }
    }
};

} // namespace capture

#ifndef CAPTURE_TEST
int main(int argc, char **argv) {
    bool demo = argc > 1 && QString(argv[1]) == "--demo";
    int arg = demo ? 2 : 1;
    if (argc > arg + 1 || (argc == arg + 1 && QString::fromLocal8Bit(argv[arg]).startsWith('-'))) {
        std::puts("Usage: livecapture [--demo] [session-root]\n"
                  "  --demo   Simulate a camera and save sample PNG files without USB access.");
        return argc == 2 && (QString(argv[1]) == "--help" || QString(argv[1]) == "-h") ? 0 : 2;
    }
    QApplication app(argc, argv);
    capture::setupTheme();
    capture::Window window(app.arguments().value(arg), demo);
    window.show();
    return app.exec();
}
#endif
