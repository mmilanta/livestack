#pragma once

#include "capture_dialogs.hpp"
#include "demo_camera.hpp"

#include <QFutureWatcher>
#include <QGraphicsPixmapItem>
#include <QGraphicsView>
#include <QImageReader>
#include <QTimer>
#include <QWheelEvent>
#include <QtConcurrentRun>
#include <libraw/libraw.h>

namespace capture {

inline QImage readPreview(const QString &path) {
    if (path.endsWith(".nef", Qt::CaseInsensitive)) {
        // Use the camera's embedded JPEG without demosaicing the raw sensor data.
        LibRaw raw;
        if (raw.open_file(QFile::encodeName(path).constData()) != LIBRAW_SUCCESS ||
            raw.unpack_thumb() != LIBRAW_SUCCESS) return {};
        const auto &thumb = raw.imgdata.thumbnail;
        if (thumb.tformat != LIBRAW_THUMBNAIL_JPEG) return {};
        return QImage::fromData(reinterpret_cast<const uchar *>(thumb.thumb), thumb.tlength, "JPEG");
    }
    QImageReader reader(path);
    reader.setAutoTransform(true);
    return reader.read();
}

class FrameView : public QGraphicsView {
    QGraphicsScene scene;
    QGraphicsPixmapItem *photo = scene.addPixmap({});
    bool fitted = true;
public:
    FrameView() {
        setScene(&scene);
        setObjectName("frameView");
        setFrameShape(QFrame::NoFrame);
        setBackgroundBrush(QColor("#090b10"));
        setDragMode(ScrollHandDrag);
        setTransformationAnchor(AnchorUnderMouse);
        photo->setTransformationMode(Qt::SmoothTransformation);
        photo->setShapeMode(QGraphicsPixmapItem::BoundingRectShape);
        setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        setFocusPolicy(Qt::StrongFocus);
        setAccessibleName("Frame preview");
    }
    void display(const QImage &image) {
        photo->setPixmap(QPixmap::fromImage(image));
        scene.setSceneRect(photo->boundingRect());
        fit();
    }
    void fit() {
        fitted = true;
        if (!photo->pixmap().isNull()) fitInView(photo, Qt::KeepAspectRatio);
    }
    void zoom(double factor) {
        if (photo->pixmap().isNull()) return;
        const double current = transform().m11();
        const double minimum = qMin(viewport()->width() / photo->boundingRect().width(),
                                    viewport()->height() / photo->boundingRect().height());
        if (current * factor <= minimum) { fit(); return; }
        fitted = false;
        if (current * factor <= 16) scale(factor, factor);
    }
    void resizeEvent(QResizeEvent *event) override {
        QGraphicsView::resizeEvent(event);
        if (fitted) fit();
    }
    void wheelEvent(QWheelEvent *event) override {
        zoom(std::pow(1.25, event->angleDelta().y() / 120.0));
        event->accept();
    }
    void mouseDoubleClickEvent(QMouseEvent *) override { fit(); }
};

class Preview : public QWidget {
    struct Frame {
        QStringList names;
        QString name;
        QImage image;
    };
    bool demo;
    QString directory, selected;
    Frame current;
    FrameView *view = new FrameView;
    QLabel *title = label("Preview"), *counter = label("", "hint");
    QLabel *empty = label("No photos in this folder", "hint");
    QPushButton *previous = new QPushButton("‹"), *next = new QPushButton("›");
    QPushButton *latest = new QPushButton("Latest");
    QTimer debounce;
    QFutureWatcher<Frame> loader;
    bool pending = false;

    void refresh() {
        if (!isVisible()) return;
        pending = true;
        debounce.start(100);
    }

    void load() {
        if (!isVisible() || loader.isRunning() || !pending) return;
        pending = false;
        // Only one image is decoded at a time, even while typing a path.
        loader.setFuture(QtConcurrent::run([dir = directory, name = selected, sample = demo] {
            Frame frame;
            if (dir.isEmpty()) return frame;
            QDir folder(dir);
            frame.names = folder.entryList({"*.nef", "*.jpg", "*.jpeg", "*.png"},
                                           QDir::Files | QDir::NoSymLinks, QDir::Time);
            if (!frame.names.isEmpty()) {
                frame.name = frame.names.contains(name) ? name : frame.names.first();
                frame.image = readPreview(folder.filePath(frame.name));
            } else if (sample) {
                frame.image = demoFrame({}, 0);
            }
            return frame;
        }));
    }

    void display() {
        if (!isVisible()) return;
        if (pending) { load(); return; }
        current = loader.result();
        int i = current.names.indexOf(current.name);
        int n = current.names.size();
        if (i <= 0) selected.clear();
        bool available = !current.image.isNull();
        QString caption = i >= 0 ? current.name : available ? "Demo preview" : "Preview";
        title->setText(caption);
        title->setToolTip(caption);
        counter->setText(n ? QString("%1 / %2").arg(n - i).arg(n) : "");
        previous->setEnabled(i >= 0 && i + 1 < n);
        next->setEnabled(i > 0);
        latest->setEnabled(i > 0);
        empty->setText(n ? "Preview unavailable" : "New photos will appear here");
        empty->setVisible(!available);
        view->setVisible(available);
        view->display(current.image);
        current.image = {};
    }

    void moveBy(int offset) {
        int i = current.names.indexOf(current.name) + offset;
        if (i < 0 || i >= current.names.size()) return;
        selected = i ? current.names[i] : QString();
        refresh();
    }

public:
    explicit Preview(bool demoMode) : demo(demoMode) {
        setObjectName("preview");
        setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Ignored);
        auto *layout = new QVBoxLayout(this);
        layout->setContentsMargins(12, 8, 12, 8);
        auto *header = new QHBoxLayout;
        title->setObjectName("frameTitle");
        title->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        header->addWidget(title, 1);
        auto *out = new QPushButton("−");
        auto *in = new QPushButton("+");
        auto *fit = new QPushButton("Fit");
        header->addWidget(out);
        header->addWidget(in);
        header->addWidget(fit);
        layout->addLayout(header);
        layout->addWidget(view, 1);
        empty->setAlignment(Qt::AlignCenter);
        layout->addWidget(empty, 1);
        view->hide();
        auto *footer = new QHBoxLayout;
        footer->addWidget(previous);
        footer->addWidget(counter);
        footer->addWidget(next);
        footer->addStretch();
        footer->addWidget(latest);
        layout->addLayout(footer);
        for (auto *button : {previous, next, in, out}) button->setMinimumWidth(32);
        previous->setToolTip("Previous frame  Alt+Left");
        next->setToolTip("Next frame  Alt+Right");
        latest->setToolTip("Follow new frames  Alt+End");
        previous->setShortcut(QKeySequence("Alt+Left"));
        next->setShortcut(QKeySequence("Alt+Right"));
        latest->setShortcut(QKeySequence("Alt+End"));
        fit->setShortcut(QKeySequence("Ctrl+0"));
        in->setShortcut(QKeySequence("Ctrl++"));
        out->setShortcut(QKeySequence("Ctrl+-"));
        connect(previous, &QPushButton::clicked, this, [this]{ moveBy(1); });
        connect(next, &QPushButton::clicked, this, [this]{ moveBy(-1); });
        connect(latest, &QPushButton::clicked, this, [this]{ selected.clear(); refresh(); });
        connect(fit, &QPushButton::clicked, view, &FrameView::fit);
        connect(in, &QPushButton::clicked, this, [this]{ view->zoom(1.5); });
        connect(out, &QPushButton::clicked, this, [this]{ view->zoom(1 / 1.5); });
        debounce.setSingleShot(true);
        connect(&debounce, &QTimer::timeout, this, &Preview::load);
        connect(&loader, &QFutureWatcher<Frame>::finished, this, &Preview::display);
    }

    void setDirectory(const QString &path) {
        if (directory == path) return;
        directory = path;
        selected.clear();
        current = {};
        view->display({});
        view->hide();
        empty->setText("Loading preview…");
        empty->show();
        title->setText("Preview");
        counter->clear();
        refresh();
    }
    void downloaded() { refresh(); }
    void showEvent(QShowEvent *) override { refresh(); }
    void hideEvent(QHideEvent *) override {
        debounce.stop();
        view->display({});
    }
};

} // namespace capture
