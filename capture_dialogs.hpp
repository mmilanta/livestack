#pragma once

#include "capture.hpp"
#include <QComboBox>
#include <QDateTimeEdit>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFileSystemModel>
#include <QGridLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QPainter>
#include <QPushButton>
#include <QShortcut>
#include <QStyle>
#include <QTableWidget>
#include <QTreeView>
#include <QVBoxLayout>

namespace capture {

// Keep the dropdown affordance without a raised button around each arrow.
class Choice : public QComboBox {
    void paintEvent(QPaintEvent *event) override {
        QComboBox::paintEvent(event);
        if (isEditable() && count() == 0) return;
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        p.setPen(QPen(palette().color(QPalette::PlaceholderText), 1.4, Qt::SolidLine, Qt::RoundCap));
        p.translate(isRightToLeft() ? 10 : width() - 10, height() / 2);
        p.drawPolyline(QPolygonF{{-3, -1.5}, {0, 1.5}, {3, -1.5}});
    }
};

inline QLabel *label(const QString &text, const char *role = "") {
    auto *l = new QLabel(text);
    l->setTextFormat(Qt::PlainText);
    l->setProperty("role", role);
    return l;
}

inline void setRole(QLabel *l, const char *role) {
    if (l->property("role").toString() == role) return;
    l->setProperty("role", role);
    l->style()->unpolish(l);
    l->style()->polish(l);
}

inline QDialogButtonBox *buttons(QDialog &dialog, QString action = "OK") {
    auto *box = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    box->button(QDialogButtonBox::Ok)->setText(action);
    QObject::connect(box, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    QObject::connect(box, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    return box;
}

inline void pickDirectory(QWidget *parent, QLineEdit *field, QString base = {}) {
    QDialog dialog(parent);
    dialog.setWindowTitle(base.isEmpty() ? "Session root" : "Subfolder");
    auto *layout = new QVBoxLayout(&dialog);
    auto *tree = new QTreeView;
    auto *model = new QFileSystemModel(tree);
    model->setFilter(QDir::Dirs | QDir::NoDotAndDotDot);
    tree->setModel(model);
    tree->setRootIndex(model->setRootPath(base.isEmpty() ? QDir::rootPath() : base));
    for (int col = 1; col < model->columnCount(); ++col) tree->hideColumn(col);
    tree->setHeaderHidden(true);
    QString initial = base.isEmpty() ? rootPath(field->text()) : destination(base, field->text());
    auto index = initial.isEmpty() ? QModelIndex() : model->index(initial);
    tree->setCurrentIndex(index);
    tree->scrollTo(index);
    layout->addWidget(tree);
    layout->addWidget(buttons(dialog, "Choose"));
    dialog.resize(510, 420);
    if (dialog.exec() != QDialog::Accepted || !tree->currentIndex().isValid()) return;
    auto selected = model->filePath(tree->currentIndex());
    field->setText(base.isEmpty() ? selected : QDir(base).relativeFilePath(selected));
}

inline QStringList options(const Setting &s) {
    if (s.type == "TOGGLE") return {"Off", "On"};
    return s.choices;
}

inline QString display(const Setting &s, const QString &value) {
    if (s.type == "TOGGLE" && (value == "0" || value == "1")) return value == "1" ? "On" : "Off";
    return value;
}

// Edit a copy so Escape discards the entire dialog, including filtered rows.
inline bool editSettings(QWidget *parent, const Config &config, QVariantMap &values) {
    QDialog dialog(parent);
    dialog.setWindowTitle("All camera settings");
    auto *layout = new QVBoxLayout(&dialog);
    auto *search = new QLineEdit;
    search->setPlaceholderText("Filter by name or camera path");
    search->setClearButtonEnabled(true);
    layout->addWidget(search);
    auto *table = new QTableWidget(0, 2);
    table->setHorizontalHeaderLabels({"Setting", "Value"});
    table->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
    table->verticalHeader()->hide();
    table->verticalHeader()->setDefaultSectionSize(std::max(34, table->fontMetrics().height() * 2));
    table->setShowGrid(false);
    table->setAlternatingRowColors(true);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    layout->addWidget(table);
    QVariantMap draft = values;
    QStringList filters;
    for (auto it = config.begin(); it != config.end(); ++it) {
        const auto &s = it.value();
        const QString key = it.key();
        const QString value = values.value(key, s.value).toString();
        int row = table->rowCount();
        table->insertRow(row);
        QString title = s.label.isEmpty() ? s.name() : s.label;
        filters << title + " " + s.path;
        auto *name = new QTableWidgetItem(title);
        name->setToolTip(s.path);
        table->setItem(row, 0, name);
        auto change = [&, key](const QString &text) { draft[key] = text; };
        if (!s.writable()) {
            auto *item = new QTableWidgetItem(display(s, value));
            item->setToolTip(value + "\nRead only");
            item->setForeground(table->palette().color(QPalette::Disabled, QPalette::Text));
            table->setItem(row, 1, item);
        } else if (!options(s).isEmpty()) {
            auto *combo = new Choice;
            combo->addItems(options(s));
            if (combo->findText(display(s, value)) < 0) combo->addItem(display(s, value));
            combo->setCurrentText(display(s, value));
            QObject::connect(combo, &QComboBox::currentTextChanged, change);
            table->setCellWidget(row, 1, combo);
        } else if (s.type == "RANGE") {
            auto *spin = new QDoubleSpinBox;
            spin->setDecimals(6);
            spin->setRange(s.bottom, s.top);
            if (s.step > 0) spin->setSingleStep(s.step);
            spin->setValue(value.toDouble());
            QObject::connect(spin, &QDoubleSpinBox::valueChanged, [change](double v){ change(QString::number(v, 'g', 12)); });
            table->setCellWidget(row, 1, spin);
        } else if (s.type == "DATE") {
            auto *date = new QDateTimeEdit(QDateTime::fromSecsSinceEpoch(value.toLongLong()));
            date->setDisplayFormat("yyyy-MM-dd HH:mm:ss");
            QObject::connect(date, &QDateTimeEdit::dateTimeChanged, [change](QDateTime v){ change(QString::number(v.toSecsSinceEpoch())); });
            table->setCellWidget(row, 1, date);
        } else {
            auto *text = new QLineEdit(value);
            QObject::connect(text, &QLineEdit::textChanged, change);
            table->setCellWidget(row, 1, text);
        }
        if (auto *editor = table->cellWidget(row, 1)) editor->setAccessibleName(title);
    }
    QObject::connect(search, &QLineEdit::textChanged, [&](const QString &filter) {
        for (int i = 0; i < filters.size(); ++i)
            table->setRowHidden(i, !filters[i].contains(filter, Qt::CaseInsensitive));
    });
    auto *down = new QShortcut(Qt::Key_Down, search, [table]{
        for (int row = 0; row < table->rowCount(); ++row) {
            if (table->isRowHidden(row)) continue;
            if (auto *editor = table->cellWidget(row, 1)) {
                table->setCurrentCell(row, 1);
                editor->setFocus(Qt::TabFocusReason);
                break;
            }
        }
    });
    down->setContext(Qt::WidgetShortcut);
    new QShortcut(QKeySequence::Find, &dialog, [=]{ search->setFocus(); search->selectAll(); });
    new QShortcut(QKeySequence("Ctrl+Return"), &dialog, [&dialog]{ dialog.accept(); });
    layout->addWidget(label("↓ Edit match   Ctrl+F Filter   Ctrl+Enter Use settings", "hint"));
    layout->addWidget(buttons(dialog, "Use settings"));
    dialog.resize(600, 450);
    if (dialog.exec() != QDialog::Accepted) return false;
    values = draft;
    return true;
}

inline void showKeys(QWidget *parent) {
    QDialog dialog(parent);
    dialog.setWindowTitle("LiveCapture shortcuts");
    auto *grid = new QGridLayout(&dialog);
    grid->setContentsMargins(22, 18, 22, 18);
    grid->setHorizontalSpacing(24);
    auto row = [&](QString keys, QString action) {
        int n = grid->rowCount();
        grid->addWidget(label(keys, "section"), n, 0);
        grid->addWidget(label(action), n, 1);
    };
    row("Ctrl+Enter", "Start capture");
    row("Esc", "Stop after this shot, or dismiss a dialog");
    row("F5 / F11", "Rescan cameras / full screen");
    row("Alt+← / → / End", "Previous / next / follow latest photo");
    row("Ctrl++ / − / 0", "Zoom in / out / fit preview");
    row("Ctrl+P / Ctrl+S", "Pick / save preset");
    row("Ctrl+,", "All camera settings");
    row("Ctrl+F / ↓", "Filter settings / edit first match");
    row("Alt+S / A / I", "Shutter / aperture / ISO");
    row("Alt+M / Q / N", "Mode / quality / long exposure NR");
    row("Alt+F / T / B", "Frames / interval / bulb duration");
    row("Alt+R / D", "Root / subfolder");
    row("Tab / Shift+Tab", "Next / previous field");
    row("Arrows / Space", "Change selection / open or activate");
    row("F1 / Ctrl+?", "Show shortcuts");
    row("Ctrl+Q / Ctrl+W", "Close window");
    auto *close = new QPushButton("Close");
    QObject::connect(close, &QPushButton::clicked, &dialog, [&dialog]{ dialog.accept(); });
    grid->addWidget(close, grid->rowCount(), 1);
    dialog.exec();
}

} // namespace capture
