#pragma once

#include "astro_render.hpp"

#include <QColor>
#include <QFont>
#include <QFontMetrics>
#include <QImage>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QPixmap>
#include <QPointF>
#include <QString>
#include <QStringList>
#include <QWheelEvent>
#include <QWidget>

#include <algorithm>
#include <cmath>
#include <functional>
#include <utility>

class LiveStackWindow : public QWidget {
public:
    explicit LiveStackWindow(std::function<void()> onReset = {},
                             std::function<void(StretchMode)> onStretchChanged = {},
                             StretchMode initialStretch = StretchMode::MTF,
                             std::function<void(bool)> onFilterChanged = {},
                             bool initialFilter = false)
        : onResetRequested(std::move(onReset)),
          onStretchChangedRequested(std::move(onStretchChanged)),
          onFilterChangedRequested(std::move(onFilterChanged)),
          defaultStretch(initialStretch),
          stretchMode(initialStretch),
          qualityFilter(initialFilter) {
        setWindowTitle("LiveStack");
        resize(1280, 820);
        setAttribute(Qt::WA_OpaquePaintEvent);
        setMouseTracking(true);
    }

    void setWaiting(const QString &text) {
        waitingText = text;
        setWindowTitle("LiveStack — Waiting");
        update();
    }

    void setIncoming(const QString &filename, int queued) {
        isBusy = true;
        incomingName = filename;
        queuedCount = queued;
        update();
    }

    void showFrame(QImage image, int count, int numStars, double frameFwhm,
                   const QString &focus, const QString &status,
                   bool slow, bool reset, int queued) {
        isBusy = false;
        incomingName.clear();
        stackCount = count;
        queuedCount = queued;
        stars = numStars;
        fwhm = frameFwhm;
        focusText = focus;
        statusLine = status;
        isSlow = slow;
        wasMiss = reset;

        if (!image.isNull()) {
            rawMainImage = std::move(image);
            rebuildAdjustedPixmap();
        }
        QString title = (stackCount > 0)
            ? QString("LiveStack — %1 stacked%2").arg(stackCount).arg(isSlow ? " [SLOW]" : "")
            : "LiveStack";
        setWindowTitle(title);
        update();
    }

    void updateImage(QImage image) {
        if (image.isNull()) return;
        rawMainImage = std::move(image);
        rebuildAdjustedPixmap();
    }

    void setIdle(const QString &status, bool slow, int queued, bool missed) {
        isBusy = false;
        incomingName.clear();
        queuedCount = queued;
        wasMiss = missed;
        if (!status.isEmpty()) statusLine = status;
        isSlow = slow;
        update();
    }

    void showReset(int queued, const QString &text = "Stack reset — waiting for next image…") {
        rawMainImage = QImage();
        mainPixmap = QPixmap();
        stackCount = 0;
        queuedCount = queued;
        stars = 0;
        fwhm = 0.0;
        focusText.clear();
        isSlow = false;
        wasMiss = false;
        isBusy = false;
        incomingName.clear();
        statusLine.clear();
        waitingText = text;
        setWindowTitle("LiveStack — Waiting");
        resetView();
    }

protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setRenderHint(QPainter::SmoothPixmapTransform, true);

        // Pure dark astro background
        p.fillRect(rect(), QColor(5, 5, 7));

        if (!mainPixmap.isNull()) {
            const double baseScale = fitScale();
            const double scale = baseScale * userZoom;
            const double dw = mainPixmap.width() * scale;
            const double dh = mainPixmap.height() * scale;
            const double cx = width() * 0.5 + panOffset.x();
            const double cy = height() * 0.5 + panOffset.y();
            QRectF dst(cx - dw * 0.5, cy - dh * 0.5, dw, dh);
            p.drawPixmap(dst, mainPixmap, QRectF(mainPixmap.rect()));
        } else {
            QFont f("Monospace", 13);
            p.setFont(f);
            p.setPen(QColor(135, 130, 140));
            p.drawText(rect(), Qt::AlignCenter,
                       waitingText.isEmpty() ? "Waiting for images…" : waitingText);
        }

        if (showHud) {
            drawTopLeftHud(p);
            drawShortcutHint(p);
        }
    }

    void wheelEvent(QWheelEvent *e) override {
        if (mainPixmap.isNull()) return;
        const double factor = (e->angleDelta().y() > 0) ? 1.18 : (1.0 / 1.18);
        const double newZoom = std::clamp(userZoom * factor, 0.5, 16.0);
        const double ratio = newZoom / userZoom;
        QPointF center(width() * 0.5, height() * 0.5);
        QPointF cursorRel = e->position() - center - panOffset;
        panOffset -= cursorRel * (ratio - 1.0);
        userZoom = newZoom;
        if (userZoom <= 1.01 && factor < 1.0) {
            userZoom = 1.0;
            panOffset = QPointF(0, 0);
        }
        update();
    }

    void mousePressEvent(QMouseEvent *e) override {
        if (e->button() == Qt::LeftButton && !mainPixmap.isNull()) {
            dragging = true;
            lastMouse = e->position();
            setCursor(Qt::ClosedHandCursor);
        }
    }

    void mouseMoveEvent(QMouseEvent *e) override {
        if (dragging) {
            panOffset += e->position() - lastMouse;
            lastMouse = e->position();
            update();
        }
    }

    void mouseReleaseEvent(QMouseEvent *e) override {
        if (e->button() == Qt::LeftButton) {
            dragging = false;
            unsetCursor();
        }
    }

    void mouseDoubleClickEvent(QMouseEvent *) override {
        resetView();
    }

    void keyPressEvent(QKeyEvent *e) override {
        switch (e->key()) {
            case Qt::Key_Q:
            case Qt::Key_Escape:
                close();
                break;
            case Qt::Key_Space:
                resetView();
                break;
            case Qt::Key_R:
                if (!e->isAutoRepeat()) requestStackReset();
                break;
            case Qt::Key_S:
                if (!e->isAutoRepeat()) cycleStretchMode();
                break;
            case Qt::Key_F:
                if (!e->isAutoRepeat()) toggleQualityFilter();
                break;
            case Qt::Key_H:
                showHud = !showHud;
                update();
                break;
            case Qt::Key_Plus:
            case Qt::Key_Equal:
                userZoom = std::clamp(userZoom * 1.25, 0.5, 16.0);
                update();
                break;
            case Qt::Key_Minus:
                userZoom = std::clamp(userZoom / 1.25, 0.5, 16.0);
                if (userZoom <= 1.01) resetView();
                else update();
                break;
            case Qt::Key_1:
                contrast = std::clamp(contrast - 0.1, 0.3, 3.0);
                rebuildAdjustedPixmap();
                break;
            case Qt::Key_2:
                contrast = std::clamp(contrast + 0.1, 0.3, 3.0);
                rebuildAdjustedPixmap();
                break;
            case Qt::Key_3:
                brightness = std::clamp(brightness - 0.05, -0.5, 0.5);
                rebuildAdjustedPixmap();
                break;
            case Qt::Key_4:
                brightness = std::clamp(brightness + 0.05, -0.5, 0.5);
                rebuildAdjustedPixmap();
                break;
            case Qt::Key_0:
                brightness = 0.0;
                contrast = 1.0;
                if (stretchMode != defaultStretch) {
                    stretchMode = defaultStretch;
                    if (onStretchChangedRequested) onStretchChangedRequested(stretchMode);
                }
                rebuildAdjustedPixmap();
                break;
            default:
                QWidget::keyPressEvent(e);
        }
    }

private:
    double fitScale() const {
        if (mainPixmap.isNull() || mainPixmap.width() == 0 || mainPixmap.height() == 0) return 1.0;
        return std::min((double)width() / mainPixmap.width(), (double)height() / mainPixmap.height());
    }

    void requestStackReset() {
        if (onResetRequested) onResetRequested();
        statusLine = "resetting…";
        wasMiss = false;
        isSlow = false;
        update();
    }

    void cycleStretchMode() {
        stretchMode = static_cast<StretchMode>((int(stretchMode) + 1) % 4);
        if (onStretchChangedRequested) onStretchChangedRequested(stretchMode);
        update();
    }

    void toggleQualityFilter() {
        qualityFilter = !qualityFilter;
        if (onFilterChangedRequested) onFilterChangedRequested(qualityFilter);
        update();
    }

    void resetView() {
        userZoom = 1.0;
        panOffset = QPointF(0, 0);
        update();
    }

    void rebuildAdjustedPixmap() {
        if (rawMainImage.isNull()) return;
        if (std::fabs(brightness) < 1e-4 && std::fabs(contrast - 1.0) < 1e-4) {
            mainPixmap = QPixmap::fromImage(rawMainImage);
            update();
            return;
        }
        unsigned char lut[256];
        for (int i = 0; i < 256; ++i) {
            double v = (i / 255.0 - 0.5) * contrast + 0.5 + brightness;
            lut[i] = (unsigned char)std::clamp((int)std::lround(v * 255.0), 0, 255);
        }
        QImage adj = rawMainImage.convertToFormat(QImage::Format_RGB32);
        const int h = adj.height();
        const int w = adj.width();
        for (int y = 0; y < h; ++y) {
            auto *row = reinterpret_cast<unsigned int *>(adj.scanLine(y));
            for (int x = 0; x < w; ++x) {
                unsigned int px = row[x];
                unsigned int r = lut[(px >> 16) & 0xFFu];
                unsigned int g = lut[(px >> 8) & 0xFFu];
                unsigned int b = lut[px & 0xFFu];
                row[x] = 0xFF000000u | (r << 16) | (g << 8) | b;
            }
        }
        mainPixmap = QPixmap::fromImage(adj);
        update();
    }

    void drawShadowText(QPainter &p, int x, int y, const QString &text, const QColor &col) {
        p.setPen(QColor(0, 0, 0, 210));
        p.drawText(x + 1, y + 1, text);
        p.setPen(col);
        p.drawText(x, y, text);
    }

    void drawShortcutHint(QPainter &p) {
        QStringList state;
        state << stretch_mode_name(stretchMode);
        if (qualityFilter) state << "Filter";
        if (std::fabs(brightness) >= 1e-4 || std::fabs(contrast - 1.0) >= 1e-4) {
            state << QString("C:%1% B:%2%")
                         .arg((int)std::lround(contrast * 100))
                         .arg((int)std::lround(brightness * 100));
        }
        QString line = "[R]eset stack · [S]tretch · [F]ilter · [1/2] Contrast · [3/4] Bright · [0] Reset · [Space] Fit · [H]UD · [Q]uit   ("
                       + state.join(", ") + ")";

        QFont f("Monospace", 9);
        p.setFont(f);
        drawShadowText(p, 14, height() - 12, line, QColor(220, 220, 225, 190));
    }

    void drawTopLeftHud(QPainter &p) {
        QString headline;
        QColor headCol(240, 240, 245);
        if (stackCount <= 0 && mainPixmap.isNull() && !isBusy) {
            headline = "Waiting for images…";
        } else if (wasMiss) {
            headline = (stackCount > 0)
                ? QString("%1 stacked · miss").arg(stackCount)
                : "0 stacked · miss";
            headCol = QColor(255, 100, 95);
        } else {
            headline = QString("%1 stacked").arg(stackCount);
            if (stackCount >= 1) headCol = QColor(100, 225, 130);
        }

        QString statsPart = focusText;
        if (statsPart.isEmpty() && stars > 0)
            statsPart = QString("%1 stars · FWHM %2").arg(stars).arg(fwhm, 0, 'f', 1);

        QString queuePart;
        if (isBusy && !incomingName.isEmpty()) {
            queuePart = QString("stacking %1 · %2 in queue").arg(incomingName).arg(queuedCount);
        } else if (queuedCount > 0) {
            queuePart = QString("%1 in queue").arg(queuedCount);
        }

        QFont fHud("Monospace", 9, QFont::DemiBold);
        QFont fSub("Monospace", 9);
        QFontMetrics fmH(fHud);
        QFontMetrics fmS(fSub);

        int x = 14;
        int ty = 10 + fmH.ascent();
        p.setFont(fHud);
        drawShadowText(p, x, ty, headline, headCol);
        x += fmH.horizontalAdvance(headline);

        p.setFont(fSub);
        QColor muted(220, 220, 226, 210);
        // Keep related values together when the HUD spans multiple lines.
        auto drawFields = [&](const QString &text, const QColor &color) {
            for (const auto &field : text.split(" · ", Qt::SkipEmptyParts)) {
                QString part = " · " + field;
                if (x + fmS.horizontalAdvance(part) > width() - 14) {
                    x = 14;
                    ty += fmS.lineSpacing();
                    part = field;
                }
                drawShadowText(p, x, ty, part, color);
                x += fmS.horizontalAdvance(part);
            }
        };
        drawFields(statsPart, muted);
        drawFields(statusLine, isSlow ? QColor(255, 110, 100) : muted);
        drawFields(queuePart, muted);
    }

    std::function<void()> onResetRequested;
    std::function<void(StretchMode)> onStretchChangedRequested;
    std::function<void(bool)> onFilterChangedRequested;
    StretchMode defaultStretch = StretchMode::MTF;
    StretchMode stretchMode = StretchMode::MTF;
    bool qualityFilter = false;
    QImage rawMainImage;
    QPixmap mainPixmap;
    double brightness = 0.0;
    double contrast = 1.0;
    QString waitingText;
    QString statusLine;
    QString incomingName;
    int stackCount = 0;
    int queuedCount = 0;
    int stars = 0;
    double fwhm = 0.0;
    QString focusText;
    bool isSlow = false;
    bool wasMiss = false;
    bool isBusy = false;
    bool showHud = true;

    double userZoom = 1.0;
    QPointF panOffset{0, 0};
    bool dragging = false;
    QPointF lastMouse;
};
