#pragma once

#include "capture.hpp"
#include <QImage>
#include <QPainter>
#include <QRandomGenerator>
#include <cmath>

namespace capture {

inline Config demoSettings() {
    QList<Setting> list;
    auto add = [&](QString name, QString title, QString value, QStringList choices = {}) {
        Setting s;
        s.path = "/main/demo/" + name;
        s.label = title;
        s.value = value;
        s.choices = choices;
        s.type = choices.isEmpty() ? "TEXT" : "RADIO";
        list << s;
    };
    add("shutterspeed2", "Shutter speed", "1/2",
        {"1/8000", "1/1000", "1/250", "1/125", "1/60", "1/10", "1/2", "1", "2", "5", "10", "15", "20", "30", "Bulb"});
    add("f-number", "Aperture", "f/2.2", {"f/1.8", "f/2", "f/2.2", "f/2.8", "f/4", "f/5.6", "f/8", "f/11"});
    add("iso", "ISO", "3200", {"64", "100", "200", "400", "800", "1600", "3200", "6400", "12800"});
    add("expprogram", "Exposure mode", "M", {"M", "A", "S", "P"});
    add("imagequality", "Image quality", "NEF (Raw)", {"NEF (Raw)", "JPEG Fine", "NEF + JPEG"});
    add("longexpnr", "Long exposure noise reduction", "Off", {"Off", "On"});
    add("whitebalance", "White balance", "Daylight", {"Auto", "Daylight", "Cloudy", "Tungsten"});
    add("comment", "Image comment", "");
    add("batterylevel", "Battery level", "92%");
    list.last().readOnly = true;
    return indexSettings(list);
}

// Produce a small, reproducible star field. Never create a pretend raw file.
inline QImage demoFrame(const Config &config, int frame) {
    QImage image(640, 420, QImage::Format_RGB32);
    image.fill(QColor("#080d20"));
    QPainter painter(&image);
    painter.setRenderHint(QPainter::Antialiasing);
    QRandomGenerator random(810);
    painter.setPen(Qt::NoPen);
    for (int i = 0; i < 750; ++i) {
        double radius = 0.3 + 1.7 * std::pow(random.generateDouble(), 9);
        painter.setBrush(QColor(220, 230, 255, random.bounded(75, 256)));
        QPointF p((random.bounded(image.width()) + frame) % image.width(), random.bounded(image.height()));
        painter.drawEllipse(p, radius, radius);
    }
    painter.end();
    for (const auto &setting : config) image.setText(setting.name(), setting.value);
    return image;
}

} // namespace capture
