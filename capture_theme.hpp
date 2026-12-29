#pragma once

#include <QApplication>
#include <QFileSystemWatcher>
#include <QDir>
#include <QRegularExpression>
#include <QTimer>

namespace capture {

inline void applyTheme(const QString &path) {
    QMap<QString, QColor> colors;
    QFile file(path);
    if (!path.isEmpty() && file.open(QFile::ReadOnly)) {
        const QRegularExpression entry(R"(^\s*(\w+)\s*=\s*["']?(#[\da-fA-F]{6}))");
        while (!file.atEnd()) {
            auto m = entry.match(QString::fromUtf8(file.readLine()));
            if (m.hasMatch()) colors[m.captured(1)] = QColor(m.captured(2));
        }
    }
    QColor bg = colors.value("background", QColor("#181b28"));
    QColor fg = colors.value("foreground", QColor("#e6ecff"));
    QColor accent = colors.value("accent", QColor("#3d95ff"));
    auto blend = [&](double amount) {
        return QColor::fromRgbF(bg.redF() + (fg.redF() - bg.redF()) * amount,
                                bg.greenF() + (fg.greenF() - bg.greenF()) * amount,
                                bg.blueF() + (fg.blueF() - bg.blueF()) * amount);
    };
    QColor ink = qGray(accent.rgb()) > 115 ? Qt::black : Qt::white;
    QPalette p;
    p.setColor(QPalette::Window, bg);
    p.setColor(QPalette::Base, colors.value("dark_background", blend(.04)));
    p.setColor(QPalette::AlternateBase, blend(.05));
    p.setColor(QPalette::Button, blend(.10));
    p.setColor(QPalette::Highlight, accent);
    p.setColor(QPalette::HighlightedText, ink);
    p.setColor(QPalette::PlaceholderText, blend(.65));
    p.setColor(QPalette::ToolTipBase, bg);
    p.setColor(QPalette::ToolTipText, fg);
    for (auto role : {QPalette::Text, QPalette::WindowText, QPalette::ButtonText}) {
        p.setColor(role, fg);
        p.setColor(QPalette::Disabled, role, blend(.55));
    }
    qApp->setPalette(p);
    qApp->setStyleSheet(QString(R"(
        QWidget { font-family: "JetBrainsMono Nerd Font", monospace; }
        QWidget#preview { background: palette(base); }
        QLabel[role="heading"] { font-weight: bold; font-size: 13pt; }
        QLabel[role="section"] { color: %1; font-weight: bold; letter-spacing: 1px; }
        QLabel[role="hint"] { color: %2; }
        QLabel[role="live"] { color: %3; font-weight: bold; }
        QLabel[role="error"] { color: %4; }
        QFrame[frameShape="4"] { color: %5; max-height: 1px; }
        QPushButton, QComboBox, QSpinBox, QDoubleSpinBox, QLineEdit, QDateTimeEdit {
            border: 1px solid transparent; min-height: 1.1em; padding: 2px 6px;
        }
        QComboBox, QSpinBox, QDoubleSpinBox, QLineEdit, QDateTimeEdit { background: palette(base); }
        QComboBox QLineEdit, QAbstractSpinBox QLineEdit { border: none; padding: 0; min-height: 0; }
        QPushButton { background: transparent; color: %1; }
        QPushButton:disabled { color: %2; }
        QComboBox[compact="true"] { background: transparent; }
        QComboBox::drop-down { border: none; width: 18px; }
        QComboBox:enabled:hover, QLineEdit:enabled:hover, QAbstractSpinBox:enabled:hover { border-color: %5; }
        QPushButton:enabled:hover, QComboBox:enabled:hover { background: %6; }
        QPushButton:pressed { background: %5; }
        QPushButton#start, QPushButton#stop { min-height: 1.65em; padding: 2px 10px; }
        QPushButton#start:enabled { color: %7; background: %1; font-weight: bold; }
        QPushButton#stop { color: %4; border-color: %4; font-weight: bold; }
        QPushButton:focus, QComboBox:focus, QLineEdit:focus, QAbstractSpinBox:focus,
        QTableWidget:focus, QTreeView:focus { border: 1px solid %1; }
        QPushButton#start:focus, QPushButton#start:hover { border: 1px solid palette(text); }
        QCheckBox:focus { color: %1; }
        QCheckBox::indicator { border: 1px solid %2; width: 14px; height: 14px; }
        QCheckBox::indicator:checked { background: %1; border: 3px solid palette(base); }
        QProgressBar { background: %5; border: 0; max-height: 2px; }
        QProgressBar::chunk { background: %1; }
        QAbstractItemView { selection-background-color: %1; selection-color: %7; }
        QAbstractItemView::item { padding: 4px; }
    )").arg(accent.name(), blend(.72).name(), colors.value("green", accent).name(),
            colors.value("red", QColor("#ff586e")).name(), blend(.17).name(), blend(.16).name(), ink.name()));
}

inline void setupTheme() {
    qApp->setStyle("Fusion");
    QFont font = qApp->font();
    if (font.pointSizeF() > 0) font.setPointSizeF(qMax(9.0, font.pointSizeF() - 1));
    qApp->setFont(font);
    const QString dir = QDir::homePath() + "/.local/state/omarchy/current";
    const QString file = dir + "/theme/colors.toml";
    auto *watcher = new QFileSystemWatcher(qApp);
    auto reload = [=] {
        applyTheme(file);
        for (const QString &path : {dir, dir + "/theme", file})
            if (QFileInfo::exists(path) && !watcher->files().contains(path) &&
                !watcher->directories().contains(path)) watcher->addPath(path);
    };
    auto *debounce = new QTimer(watcher);
    debounce->setSingleShot(true);
    QObject::connect(debounce, &QTimer::timeout, reload);
    QObject::connect(watcher, &QFileSystemWatcher::directoryChanged, [=] { debounce->start(100); });
    QObject::connect(watcher, &QFileSystemWatcher::fileChanged, [=] { debounce->start(100); });
    reload();
}

} // namespace capture
