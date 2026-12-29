#pragma once

#include <algorithm>
#include <QDateTime>
#include <QDir>
#include <QMap>
#include <QRegularExpression>
#include <QVariantMap>

namespace capture {

// All files from one exposure (e.g. NEF and JPEG) share a timestamp.
inline QString timestamp(const QDateTime &time) { return time.toString("yyyyMMdd_HHmmss_zzz"); }

inline QString frameStamp(const QDir &directory, QDateTime time) {
    for (;;) {
        auto stamp = timestamp(time);
        if (directory.entryList({stamp + ".*"}, QDir::AllEntries).isEmpty()) return stamp;
        time = time.addMSecs(1);
    }
}

struct Device {
    QString model, port;
};

inline QList<Device> devices(const QString &output) {
    QList<Device> result;
    const QRegularExpression row(R"(^(.+?)\s+(\S+:\S*)$)");
    for (const auto &line : output.split('\n')) {
        auto match = row.match(line.trimmed());
        if (match.hasMatch()) result.append({match.captured(1), match.captured(2)});
    }
    return result;
}

struct Setting {
    QString path, label, type, value;
    QStringList choices;
    double bottom = 0, top = 0, step = 0;
    bool readOnly = false;

    QString name() const { return path.section('/', -1); }
    bool writable() const {
        // Actions include shutter release, card operations and power controls.
        return !readOnly && !path.contains("/actions/") &&
               (type == "TEXT" || type == "DATE" || type == "RANGE" ||
                type == "TOGGLE" || type == "RADIO" || type == "MENU");
    }
};

inline QList<Setting> settings(const QString &output) {
    QList<Setting> result;
    for (const auto &line : output.split('\n')) {
        if (line.startsWith('/') && !line.contains(' ')) {
            result.append(Setting{});
            result.last().path = line.trimmed();
            continue;
        }
        if (result.isEmpty()) continue;
        auto &s = result.last();
        auto value = line.section(": ", 1);
        if (line.startsWith("Label:")) s.label = value;
        else if (line.startsWith("Type:")) s.type = value;
        else if (line.startsWith("Readonly:")) s.readOnly = value.toInt();
        else if (line.startsWith("Current:")) s.value = value;
        else if (line.startsWith("Choice:")) s.choices.append(value.section(' ', 1));
        else if (line.startsWith("Bottom:")) s.bottom = value.toDouble();
        else if (line.startsWith("Top:")) s.top = value.toDouble();
        else if (line.startsWith("Step:")) s.step = value.toDouble();
    }
    return result;
}

// Keep presets portable across the names used by different camera drivers.
struct Field {
    QString label;
    QStringList names;
    QString id() const { return names.first(); }
};

inline const QList<Field> fields = {
    {"&Shutter", {"shutterspeed2", "shutterspeed"}},
    {"&Aperture", {"f-number", "aperture"}},
    {"&ISO", {"iso"}},
    {"&Mode", {"expprogram", "autoexposuremode"}},
    {"&Quality", {"imagequality", "imageformat"}},
    {"Long exposure &NR", {"longexpnr", "longexpnrmode"}}
};

using Config = QMap<QString, Setting>;

inline Config indexSettings(const QList<Setting> &list) {
    Config config;
    for (const auto &s : list) config.insert(s.path, s);
    for (const auto &field : fields) {
        for (const auto &name : field.names) {
            auto it = std::find_if(list.begin(), list.end(), [&](const Setting &s) {
                return s.name() == name && s.writable();
            });
            if (it == list.end()) continue;
            config.remove(it->path);
            config.insert(field.id(), *it);
            break;
        }
    }
    return config;
}

struct Preset {
    QVariantMap values;
    QString folder;
    int frames = 1, interval = 0, bulb = 60;
    bool includeFolder = false;

    QVariantMap serialize() const {
        QVariantMap data{{"values", values}, {"frames", frames}, {"interval", interval}, {"bulb", bulb}};
        if (includeFolder) data["folder"] = folder;
        return data;
    }
    static Preset load(const QVariantMap &data) {
        return {data.value("values").toMap(), data.value("folder").toString(),
                data.value("frames").toInt(), data.value("interval").toInt(),
                data.value("bulb", 60).toInt(), data.contains("folder")};
    }
};

inline QMap<QString, Preset> defaults() {
    QMap<QString, Preset> result;
    auto add = [&](QString name, QString folder, QString shutter, QString iso, int count, int interval) {
        result[name] = {{{"expprogram", "M"}, {"imagequality", "NEF (Raw)"}, {"f-number", "f/2.2"},
                         {"iso", iso}, {"shutterspeed2", shutter}, {"longexpnr", "Off"}},
                        folder, count, interval, 60, true};
    };
    add("Stream", "stream", "1/2", "3200", 0, 10);
    add("Lights", "lights", "30", "800", 120, 35);
    add("Darks", "darks", "30", "800", 25, 35);
    add("Biases", "biases", "1/8000", "800", 40, 3);
    add("Flats", "flats", "1/60", "800", 25, 3);
    return result;
}

inline QString rootPath(QString path) {
    if (path == "~" || path.startsWith("~/")) path.replace(0, 1, QDir::homePath());
    return path.isEmpty() ? QString() : QDir(path).absolutePath();
}

inline QString destination(const QString &root, const QString &folder, bool create = false) {
    if (root.isEmpty() || QDir::isAbsolutePath(folder) || folder.split('/').contains("..")) return {};
    QDir dir(rootPath(root));
    if (create && !dir.mkpath(".")) return {};
    // Never create a directory outside the session through an existing symlink.
    const QDir base(dir.canonicalPath());
    for (const auto &part : folder.split('/', Qt::SkipEmptyParts)) {
        dir = QDir(dir.filePath(part));
        if (dir.exists()) {
            auto relative = base.relativeFilePath(dir.canonicalPath());
            if (relative == ".." || relative.startsWith("../")) return {};
        } else if (create && !dir.mkpath(".")) return {};
    }
    return dir.absolutePath();
}

} // namespace capture
