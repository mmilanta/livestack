#pragma once

#include "demo_camera.hpp"
#include <QElapsedTimer>
#include <QProcess>
#include <QTemporaryDir>
#include <QTimer>
#include <functional>
#include <optional>

namespace capture {

// Serialize USB access. A frame ends only once gphoto2 exits and the
// downloaded file is present, even when the interval is shorter than a shot.
class Camera : public QObject {
    QProcess process;
    std::optional<Config> simulation;
    QTimer timeout, next, tick;
    QElapsedTimer clock;
    Device device;
    Preset plan;
    QString directory, last;
    QDateTime shotTime;
    std::optional<QTemporaryDir> download;
    int saved = 0;
    bool stopping = false, timedOut = false;
    enum Phase { Idle, Detect, Inspect, Configure, Expose, Wait } phase = Idle;

    void simulate() {
        switch (phase) {
        case Detect:
            phase = Idle;
            detected({{"DEMO  ·  Nikon D810", "Simulated USB"}});
            break;
        case Inspect:
            phase = Idle;
            inspected(*simulation);
            break;
        case Configure:
            for (auto it = plan.values.begin(); it != plan.values.end(); ++it)
                (*simulation)[it.key()].value = it.value().toString();
            if (stopping) finish("Stopped");
            else expose();
            break;
        case Expose:
            if (demoFrame(*simulation, saved).save(download->filePath(timestamp(shotTime) + ".png"), "PNG"))
                downloaded();
            else finish("Could not save demo image. Check the destination.", true);
            break;
        default: break;
        }
    }

    void run(Phase action, QStringList args, int seconds = 30) {
        phase = action;
        if (simulation) {
            QTimer::singleShot(phase == Expose ? 1200 : 100, this, &Camera::simulate);
            return;
        }
        timedOut = false;
        if (phase != Detect)
            args = QStringList{"--camera", device.model, "--port", device.port} + args;
        process.setWorkingDirectory(phase == Expose ? download->path() : QString());
        timeout.start(seconds * 1000);
        process.start("gphoto2", args);
    }

    void update() {
        QString state;
        if (stopping) state = "Stopping…";
        else if (phase == Configure) state = "Applying settings";
        else if (phase == Wait) state = QString("Next shot in %1 s").arg((next.remainingTime() + 999) / 1000);
        else state = QString("Capturing #%1  ·  %2 s").arg(saved + 1).arg(clock.elapsed() / 1000);
        progress(state, last, saved);
    }

    void expose() {
        // Keep gphoto2 away from existing photos and publish only completed files.
        download.emplace(QDir(directory).filePath(".livecapture-XXXXXX"));
        if (!download->isValid()) {
            finish("Cannot create the download directory. Check the destination.", true);
            return;
        }
        clock.restart();
        shotTime = QDateTime::currentDateTime();
        QStringList args{"--keep", "--skip-existing", "--filename", timestamp(shotTime) + ".%C"};
        bool bulb = plan.values.value("shutterspeed2").toString().compare("Bulb", Qt::CaseInsensitive) == 0;
        if (bulb) args << "--bulb" << QString::number(plan.bulb);
        args << "--capture-image-and-download";
        run(Expose, args, 180 + (bulb ? plan.bulb : 0));
        update();
    }

    void finish(QString message, bool error = false) {
        tick.stop();
        next.stop();
        timeout.stop();
        if (download && download->isValid() && !QDir(download->path()).isEmpty()) {
            download->setAutoRemove(false);
            message = "Download retained in " + download->path() + "\n" + message;
        }
        download.reset();
        phase = Idle;
        finished(message, error);
    }

    void complete(bool ok) {
        timeout.stop();
        auto output = QString::fromLocal8Bit(process.readAllStandardOutput());
        auto errors = QString::fromLocal8Bit(process.readAllStandardError());
        if (!ok || timedOut) {
            QString message = timedOut ? "Camera timed out. Check the camera and rescan." :
                              (errors + "\n" + output).trimmed();
            finish(message.isEmpty() ? process.errorString() : message, true);
            return;
        }
        switch (phase) {
        case Detect:
            phase = Idle;
            detected(devices(output));
            break;
        case Inspect:
            phase = Idle;
            inspected(indexSettings(settings(output)));
            break;
        case Configure:
            if (stopping) finish("Stopped");
            else expose();
            break;
        case Expose:
            downloaded();
            break;
        default: break;
        }
    }

    void downloaded() {
        auto files = QDir(download->path()).entryInfoList(QDir::Files | QDir::NoSymLinks);
        if (files.isEmpty() || std::any_of(files.begin(), files.end(),
                [](const QFileInfo &f){ return f.size() == 0; })) {
            finish("No complete image was downloaded. Check the camera and destination.", true);
            return;
        }
        const QDir output(directory);
        const auto stamp = frameStamp(output, shotTime);
        for (const auto &file : files) {
            const auto name = stamp + "." + file.suffix();
            // QFile::rename refuses to replace a file created after the name check.
            if (!QFile::rename(file.filePath(), output.filePath(name))) {
                finish("Could not save " + name + " without overwriting an existing file.", true);
                return;
            }
        }
        download.reset();
        last = stamp + "." + files.first().suffix();
        ++saved;
        phase = Wait;
        if (stopping || (plan.frames && saved >= plan.frames)) {
            progress({}, last, saved);
            finish(stopping ? "Stopped" : "Complete");
        } else {
            next.start(std::max(0, plan.interval * 1000 - int(clock.elapsed())));
            update();
        }
    }

public:
    std::function<void(QList<Device>)> detected;
    std::function<void(Config)> inspected;
    std::function<void(QString, QString, int)> progress;
    std::function<void(QString, bool)> finished;

    explicit Camera(bool demo) {
        if (demo) simulation = demoSettings();
        auto env = QProcessEnvironment::systemEnvironment();
        env.insert("LC_ALL", "C");
        process.setProcessEnvironment(env);
        process.setStandardInputFile(QProcess::nullDevice());
        next.setSingleShot(true);
        next.setTimerType(Qt::PreciseTimer);
        timeout.setSingleShot(true);
        connect(&next, &QTimer::timeout, this, &Camera::expose);
        connect(&tick, &QTimer::timeout, this, &Camera::update);
        connect(&timeout, &QTimer::timeout, this, [this]{ timedOut = true; process.kill(); });
        connect(&process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error){
            if (error == QProcess::FailedToStart) finish("Cannot start gphoto2. " + process.errorString(), true);
        });
        connect(&process, &QProcess::finished, this, [this](int code, QProcess::ExitStatus exit){
            complete(code == 0 && exit == QProcess::NormalExit);
        });
    }

    bool busy() const { return phase != Idle; }
    bool capturing() const { return phase >= Configure; }
    void scan() { run(Detect, {"--auto-detect"}); }
    void inspect(Device selected) {
        device = selected;
        run(Inspect, {"--list-all-config"});
    }

    void start(Preset preset, const Config &config, const QString &path) {
        plan = preset;
        directory = path;
        saved = 0;
        last.clear();
        stopping = false;
        QStringList args;
        // Set exposure mode before controls that depend on it.
        QStringList keys = plan.values.keys();
        if (keys.removeOne("expprogram")) keys.prepend("expprogram");
        for (const auto &key : keys) {
            auto s = config.value(key);
            auto value = plan.values.value(key).toString();
            Q_ASSERT(s.writable());
            args << "--set-config-value" << s.path + "=" + value;
        }
        if (!plan.values.contains("shutterspeed2"))
            plan.values["shutterspeed2"] = config.value("shutterspeed2").value;
        tick.start(250);
        if (args.isEmpty()) expose();
        else {
            run(Configure, args);
            update();
        }
    }

    void stop() {
        if (phase == Wait) finish("Stopped");
        else if (capturing()) {
            stopping = true;
            update();
        }
    }
};

} // namespace capture
