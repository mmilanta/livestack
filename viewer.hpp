#pragma once

#include "astro_render.hpp"
#include "dso_catalog.hpp"
#include "plate_solver.hpp"

#include <QColor>
#include <QFont>
#include <QFontMetrics>
#include <QImage>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPen>
#include <QPixmap>
#include <QPointF>
#include <QPolygonF>
#include <QRectF>
#include <QString>
#include <QStringList>
#include <QWheelEvent>
#include <QWidget>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
#include <utility>
#include <vector>

class LiveStackWindow : public QWidget {
public:
    explicit LiveStackWindow(std::function<void()> onReset = {},
                             std::function<void(StretchMode)> onStretchChanged = {},
                             StretchMode initialStretch = StretchMode::MTF,
                             std::function<void(bool)> onFilterChanged = {},
                             bool initialFilter = false,
                             const astro::DsoCatalog *catalog = nullptr,
                             std::function<void(const astro::DsoObject *)> onTargetChanged = {})
        : onResetRequested(std::move(onReset)),
          onStretchChangedRequested(std::move(onStretchChanged)),
          onFilterChangedRequested(std::move(onFilterChanged)),
          onTargetChangedRequested(std::move(onTargetChanged)),
          dsoCatalog(catalog),
          defaultStretch(initialStretch),
          stretchMode(initialStretch),
          qualityFilter(initialFilter) {
        setWindowTitle("LiveStack");
        resize(1280, 820);
        setAttribute(Qt::WA_OpaquePaintEvent);
        setMouseTracking(true);
    }

    void setTarget(const astro::DsoObject *obj) {
        if (obj) {
            hasTarget = true;
            activeTarget = *obj;
        } else {
            hasTarget = false;
            activeTarget = {};
        }
        update();
    }

    void setPlateSolvingAvailable(bool available) {
        plateSolvingAvailable = available;
        update();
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
                   bool slow, bool reset, int queued,
                   const astro::PlateSolution &solution = {},
                   bool solveTried = false, int binFactor = 1) {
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
        plateSolution = solution;
        plateAttempted = solveTried;
        displayBin = std::max(1, binFactor);

        if (!image.isNull()) {
            rawMainImage = std::move(image);
            rebuildAdjustedPixmap();
        }
        QString title = (stackCount > 0)
            ? QString("LiveStack — %1 stacked%2").arg(stackCount).arg(isSlow ? " [SLOW]" : "")
            : "LiveStack";
        if (hasTarget)
            title += QString(" · %1").arg(QString::fromStdString(activeTarget.primary_label()));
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
        plateSolution = {};
        plateAttempted = false;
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

        QRectF dst;
        double scale = 1.0;
        if (!mainPixmap.isNull()) {
            const double baseScale = fitScale();
            scale = baseScale * userZoom;
            const double dw = mainPixmap.width() * scale;
            const double dh = mainPixmap.height() * scale;
            const double cx = width() * 0.5 + panOffset.x();
            const double cy = height() * 0.5 + panOffset.y();
            dst = QRectF(cx - dw * 0.5, cy - dh * 0.5, dw, dh);
            p.drawPixmap(dst, mainPixmap, QRectF(mainPixmap.rect()));
        } else {
            QFont f("Monospace", 13);
            p.setFont(f);
            p.setPen(QColor(135, 130, 140));
            p.drawText(rect(), Qt::AlignCenter,
                       waitingText.isEmpty() ? "Waiting for images…" : waitingText);
        }

        if (hasTarget && plateSolution.valid && !mainPixmap.isNull()) {
            drawTargetOverlay(p, dst, scale);
        }

        if (showHud) {
            drawTopLeftHud(p);
            drawShortcutHint(p);
        }

        if (searchOpen) {
            drawTargetPicker(p);
        }
    }

    void wheelEvent(QWheelEvent *e) override {
        if (searchOpen) {
            if (!searchResults.empty()) {
                int step = (e->angleDelta().y() > 0) ? -1 : 1;
                searchSelected = std::clamp(searchSelected + step, 0, int(searchResults.size()) - 1);
                update();
            }
            return;
        }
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
        if (searchOpen) {
            if (e->button() == Qt::LeftButton) {
                QPointF pos = e->position();
                if (clearBtnRect.isValid() && clearBtnRect.contains(pos)) {
                    applyTargetSelection(nullptr);
                    return;
                }
                for (size_t i = 0; i < pickerRowRects.size() && i < searchResults.size(); ++i) {
                    if (pickerRowRects[i].contains(pos)) {
                        applyTargetSelection(searchResults[i]);
                        return;
                    }
                }
                if (!pickerCardRect.contains(pos)) {
                    searchOpen = false;
                    update();
                }
            }
            return;
        }
        if (e->button() == Qt::LeftButton && !mainPixmap.isNull()) {
            dragging = true;
            lastMouse = e->position();
            setCursor(Qt::ClosedHandCursor);
        }
    }

    void mouseMoveEvent(QMouseEvent *e) override {
        if (searchOpen) {
            QPointF pos = e->position();
            for (size_t i = 0; i < pickerRowRects.size() && i < searchResults.size(); ++i) {
                if (pickerRowRects[i].contains(pos) && searchSelected != int(i)) {
                    searchSelected = int(i);
                    update();
                    break;
                }
            }
            return;
        }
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
        if (searchOpen) return;
        resetView();
    }

    void keyPressEvent(QKeyEvent *e) override {
        if (searchOpen) {
            handleSearchKey(e);
            return;
        }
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
            case Qt::Key_T:
            case Qt::Key_Slash:
                if (!e->isAutoRepeat()) openTargetPicker();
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
    static QString formatAngle(double deg) {
        if (deg >= 1.0) return QString("%1°").arg(deg, 0, 'f', 1);
        double arcmin = deg * 60.0;
        if (arcmin >= 1.0) return QString("%1'").arg(arcmin, 0, 'f', 1);
        return QString("%1\"").arg(arcmin * 60.0, 0, 'f', 0);
    }

    static QString formatRaDec(double ra_deg, double dec_deg) {
        double ra_h = std::fmod(ra_deg / 15.0 + 24.0, 24.0);
        int rh = int(ra_h);
        double rm = (ra_h - rh) * 60.0;
        char sign = (dec_deg < 0.0) ? '-' : '+';
        double ad = std::abs(dec_deg);
        int dd = int(ad);
        int dm = int(std::lround((ad - dd) * 60.0));
        if (dm == 60) { ++dd; dm = 0; }
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%02dh%04.1fm %c%02d°%02d'", rh, rm, sign, dd, dm);
        return QString::fromUtf8(buf);
    }

    void openTargetPicker() {
        if (!dsoCatalog || !dsoCatalog->loaded()) return;
        searchOpen = true;
        searchQuery.clear();
        refreshSearchResults();
        update();
    }

    void refreshSearchResults() {
        if (!dsoCatalog || !dsoCatalog->loaded()) {
            searchResults.clear();
            searchSelected = 0;
            return;
        }
        searchResults = dsoCatalog->search(searchQuery.toStdString(), 8);
        if (searchResults.empty()) searchSelected = 0;
        else searchSelected = std::clamp(searchSelected, 0, int(searchResults.size()) - 1);
    }

    void applyTargetSelection(const astro::DsoObject *obj) {
        searchOpen = false;
        setTarget(obj);
        if (onTargetChangedRequested) onTargetChangedRequested(obj);
    }

    void handleSearchKey(QKeyEvent *e) {
        const int key = e->key();
        if (key == Qt::Key_Escape) {
            searchOpen = false;
            update();
            return;
        }
        if (key == Qt::Key_Delete) {
            applyTargetSelection(nullptr);
            return;
        }
        if (key == Qt::Key_Return || key == Qt::Key_Enter) {
            if (!searchResults.empty() && searchSelected >= 0 &&
                searchSelected < int(searchResults.size())) {
                applyTargetSelection(searchResults[searchSelected]);
            } else if (searchQuery.trimmed().isEmpty()) {
                applyTargetSelection(nullptr);
            }
            return;
        }
        if (key == Qt::Key_Up) {
            if (!searchResults.empty())
                searchSelected = (searchSelected - 1 + int(searchResults.size())) % int(searchResults.size());
            update();
            return;
        }
        if (key == Qt::Key_Down) {
            if (!searchResults.empty())
                searchSelected = (searchSelected + 1) % int(searchResults.size());
            update();
            return;
        }
        if (key == Qt::Key_Backspace) {
            if (e->modifiers() & Qt::ControlModifier) searchQuery.clear();
            else if (!searchQuery.isEmpty()) searchQuery.chop(1);
            searchSelected = 0;
            refreshSearchResults();
            update();
            return;
        }
        if ((e->modifiers() & Qt::ControlModifier) && key == Qt::Key_U) {
            searchQuery.clear();
            searchSelected = 0;
            refreshSearchResults();
            update();
            return;
        }
        const QString text = e->text();
        if (!text.isEmpty() && !(e->modifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier))) {
            QChar ch = text[0];
            if (ch.isPrint()) {
                searchQuery += ch;
                searchSelected = 0;
                refreshSearchResults();
                update();
            }
        }
    }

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

    void drawTargetOverlay(QPainter &p, const QRectF &dst, double scale) {
        const auto proj = plateSolution.project_sky(activeTarget.ra_deg, activeTarget.dec_deg);
        if (!proj.valid) return;

        const QColor accent(255, 184, 77);       // warm astro amber
        const QColor accentInFov(100, 225, 130); // matches stacked-count green when acquired in FOV
        const QColor shadow(0, 0, 0, 210);

        if (proj.in_fov) {
            const auto disp = astro::PlateSolution::det_to_display(proj.px, proj.py, displayBin);
            const double sx = dst.left() + (disp.x + 0.5) * scale;
            const double sy = dst.top() + (disp.y + 0.5) * scale;
            const QRectF vis = QRectF(rect()).adjusted(8, 8, -8, -8);

            if (vis.contains(QPointF(sx, sy))) {
                // Draw a crisp 'X' with an open center gap so faint DSO cores remain unobstructed.
                const double rIn = 6.0;
                const double rOut = 19.0;
                auto strokeX = [&](const QColor &col, double widthPx) {
                    p.setPen(QPen(col, widthPx, Qt::SolidLine, Qt::RoundCap));
                    p.drawLine(QPointF(sx - rOut, sy - rOut), QPointF(sx - rIn, sy - rIn));
                    p.drawLine(QPointF(sx + rIn, sy + rIn), QPointF(sx + rOut, sy + rOut));
                    p.drawLine(QPointF(sx + rOut, sy - rOut), QPointF(sx + rIn, sy - rIn));
                    p.drawLine(QPointF(sx - rIn, sy + rIn), QPointF(sx - rOut, sy + rOut));
                };
                strokeX(shadow, 4.5);
                strokeX(accentInFov, 2.2);

                QFont f("Monospace", 9, QFont::DemiBold);
                p.setFont(f);
                QFontMetrics fm(f);
                QString label = QString::fromStdString(activeTarget.short_label());
                int lw = fm.horizontalAdvance(label);
                int lx = int(std::lround(sx + rOut + 8));
                int ly = int(std::lround(sy + fm.ascent() * 0.4));
                if (lx + lw > width() - 14) lx = int(std::lround(sx - rOut - 8 - lw));
                lx = std::clamp(lx, 12, std::max(12, width() - lw - 12));
                ly = std::clamp(ly, 24, std::max(24, height() - 32));
                drawShadowText(p, lx, ly, label, accentInFov);
                return;
            }

            // In camera FOV, but currently panned out of the zoomed viewport: point toward (sx, sy).
            double vx = sx - width() * 0.5;
            double vy = sy - height() * 0.5;
            double vn = std::hypot(vx, vy);
            if (vn > 1e-6) {
                drawEdgeArrow(p, vx / vn, vy / vn, "in FOV", accentInFov);
            }
            return;
        }

        // Target is outside the camera FOV: small directional arrow with FOV distance.
        QString label;
        if (plateSolution.fov_w_deg > 1e-3 && plateSolution.fov_h_deg > 1e-3) {
            const double dir_fov = 1.0 / std::hypot(proj.dir_x / plateSolution.fov_w_deg,
                                                    proj.dir_y / plateSolution.fov_h_deg);
            const double fovs = proj.sep_deg / dir_fov;
            label = QString("%1 FOV").arg(fovs, 0, 'f', fovs < 10.0 ? 1 : 0);
        } else {
            label = formatAngle(proj.sep_deg);
        }
        drawEdgeArrow(p, proj.dir_x, proj.dir_y, label, accent);
    }

    void drawEdgeArrow(QPainter &p, double dx, double dy,
                       const QString &label, const QColor &col) {
        const double cx = width() * 0.5;
        const double cy = height() * 0.5;
        const double padLeft = 36.0, padRight = 36.0;
        const double padTop = 58.0, padBottom = 42.0;
        const double rx = std::max(20.0, cx - std::max(padLeft, padRight));
        const double ry = std::max(20.0, cy - std::max(padTop, padBottom));

        // Intersect ray (cx, cy) + t*(dx, dy) with inset viewport margin.
        double t = 1e9;
        if (std::abs(dx) > 1e-9) {
            double tx = ((dx > 0 ? (width() - padRight) : padLeft) - cx) / dx;
            if (tx > 0 && tx < t) t = tx;
        }
        if (std::abs(dy) > 1e-9) {
            double ty = ((dy > 0 ? (height() - padBottom) : padTop) - cy) / dy;
            if (ty > 0 && ty < t) t = ty;
        }
        if (t > 1e8) t = std::min(rx, ry);

        const QPointF tip(cx + dx * t, cy + dy * t);
        const double angle = std::atan2(dy, dx);

        // Compact, refined arrow rotated along (dx, dy).
        p.save();
        p.translate(tip);
        p.rotate(angle * 180.0 / M_PI);

        QPolygonF head;
        head << QPointF(0.0, 0.0) << QPointF(-10.5, -5.5) << QPointF(-8.0, 0.0) << QPointF(-10.5, 5.5);

        // Dark shadow outline for contrast over stars/nebulosity
        p.setPen(QPen(QColor(0, 0, 0, 215), 4.2, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        p.drawLine(QPointF(-22.0, 0.0), QPointF(-7.5, 0.0));
        p.setBrush(QColor(0, 0, 0, 215));
        p.drawPolygon(head);

        // Slim foreground arrow
        p.setPen(QPen(col, 2.0, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        p.drawLine(QPointF(-22.0, 0.0), QPointF(-7.5, 0.0));
        p.setPen(QPen(col, 1.0, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        p.setBrush(col);
        p.drawPolygon(head);
        p.restore();

        // Clean borderless label placed inward from the arrow tail.
        if (label.isEmpty()) return;
        QFont f("Monospace", 9, QFont::DemiBold);
        QFontMetrics fm(f);
        p.setFont(f);
        const int tw = fm.horizontalAdvance(label);
        const int th = fm.height();

        const QPointF anchor(tip.x() - dx * 30.0, tip.y() - dy * 30.0);
        double tx = anchor.x() - tw * 0.5 - dx * (tw * 0.52);
        double tyTop = anchor.y() - th * 0.5 - dy * (th * 0.55);
        tx = std::clamp(tx, 14.0, std::max(14.0, double(width() - tw - 14)));
        tyTop = std::clamp(tyTop, 46.0, std::max(46.0, double(height() - th - 32)));

        drawShadowText(p, int(std::lround(tx)), int(std::lround(tyTop + fm.ascent())), label, col);
    }

    void drawTargetPicker(QPainter &p) {
        const int cardW = std::min(560, std::max(320, width() - 40));
        const int rowH = 30;
        const int headerH = 44;
        const int footerH = 26;
        const int numRows = std::max(1, int(searchResults.size()));
        const int cardH = headerH + numRows * rowH + footerH + 10;
        const int x0 = (width() - cardW) / 2;
        const int y0 = std::min(76, std::max(20, (height() - cardH) / 5));

        pickerCardRect = QRectF(x0, y0, cardW, cardH);
        pickerRowRects.clear();
        clearBtnRect = QRectF();

        // Subtle dim backdrop card
        p.setPen(QPen(QColor(95, 105, 125, 190), 1.2));
        p.setBrush(QColor(12, 14, 19, 240));
        p.drawRoundedRect(pickerCardRect, 8.0, 8.0);

        // Input box
        QRectF inputRect(x0 + 10, y0 + 8, cardW - 20, 30);
        p.setPen(QPen(QColor(255, 184, 77, 170), 1.0));
        p.setBrush(QColor(20, 23, 30, 245));
        p.drawRoundedRect(inputRect, 5.0, 5.0);

        QFont fIn("Monospace", 10, QFont::DemiBold);
        QFontMetrics fmIn(fIn);
        p.setFont(fIn);
        const int inBaseline = int(std::lround(inputRect.top() + (inputRect.height() + fmIn.ascent() - fmIn.descent()) * 0.5));
        if (searchQuery.isEmpty()) {
            p.setPen(QColor(145, 150, 162));
            p.drawText(int(inputRect.left() + 10), inBaseline,
                       "Search DSO (M31, Orion, NGC7000, Horsehead…)_");
        } else {
            p.setPen(QColor(245, 245, 250));
            p.drawText(int(inputRect.left() + 10), inBaseline, searchQuery + "_");
        }

        // Optional Clear button inside input bar on the right when a target is active
        if (hasTarget) {
            QFont fClr("Monospace", 8);
            QFontMetrics fmClr(fClr);
            QString clrTxt = QString("Clear %1 [Del]").arg(QString::fromStdString(activeTarget.primary_label()));
            int cw = fmClr.horizontalAdvance(clrTxt) + 14;
            clearBtnRect = QRectF(inputRect.right() - cw - 4, inputRect.top() + 4, cw, inputRect.height() - 8);
            p.setPen(QPen(QColor(220, 110, 100, 160), 1.0));
            p.setBrush(QColor(60, 25, 25, 190));
            p.drawRoundedRect(clearBtnRect, 4.0, 4.0);
            p.setFont(fClr);
            p.setPen(QColor(255, 165, 155));
            p.drawText(clearBtnRect, Qt::AlignCenter, clrTxt);
        }

        // Results list
        QFont fRow("Monospace", 9);
        QFont fMeta("Monospace", 8);
        QFontMetrics fmRow(fRow);
        QFontMetrics fmMeta(fMeta);

        if (searchResults.empty()) {
            p.setFont(fRow);
            p.setPen(QColor(150, 150, 160));
            p.drawText(QRectF(x0 + 14, y0 + headerH, cardW - 28, rowH),
                       Qt::AlignVCenter | Qt::AlignLeft, "No matching deep sky objects");
        } else {
            for (int i = 0; i < int(searchResults.size()); ++i) {
                const auto *obj = searchResults[i];
                QRectF rr(x0 + 8, y0 + headerH + i * rowH, cardW - 16, rowH - 2);
                pickerRowRects.push_back(rr);

                const bool sel = (i == searchSelected);
                if (sel) {
                    p.setPen(Qt::NoPen);
                    p.setBrush(QColor(255, 184, 77, 48));
                    p.drawRoundedRect(rr, 4.0, 4.0);
                }

                QString left = QString::fromStdString(obj->display_name());
                QStringList metaParts;
                if (!obj->type.empty()) metaParts << QString::fromStdString(obj->type);
                if (!obj->constellation.empty()) metaParts << QString::fromStdString(obj->constellation);
                if (obj->vmag < 90.0f) metaParts << QString("m%1").arg(obj->vmag, 0, 'f', 1);
                if (plateSolution.valid) {
                    auto pr = plateSolution.project_sky(obj->ra_deg, obj->dec_deg);
                    if (pr.valid) metaParts << (pr.in_fov ? "IN FOV" : formatAngle(pr.sep_deg));
                }
                QString right = metaParts.join(" · ");

                int rightW = fmMeta.horizontalAdvance(right);
                int availLeft = int(rr.width()) - rightW - 26;
                QString elidedLeft = fmRow.elidedText(left, Qt::ElideRight, std::max(60, availLeft));

                int base = int(std::lround(rr.top() + (rr.height() + fmRow.ascent() - fmRow.descent()) * 0.5));
                p.setFont(fRow);
                p.setPen(sel ? QColor(255, 212, 128) : QColor(232, 234, 240));
                p.drawText(int(rr.left() + 10), base, elidedLeft);

                p.setFont(fMeta);
                p.setPen(sel ? QColor(245, 200, 120, 220) : QColor(160, 165, 178));
                p.drawText(int(rr.right() - rightW - 10), base, right);
            }
        }

        // Footer hint
        QFont fFoot("Monospace", 8);
        p.setFont(fFoot);
        p.setPen(QColor(140, 145, 158));
        QRectF footRect(x0 + 12, y0 + cardH - footerH - 2, cardW - 24, footerH);
        p.drawText(footRect, Qt::AlignVCenter | Qt::AlignLeft,
                   "[↑↓] select · [Enter] lock target · [Del] clear · [Esc] close");
    }

    void drawShortcutHint(QPainter &p) {
        QStringList state;
        state << stretch_mode_name(stretchMode);
        if (qualityFilter) state << "Filter";
        if (hasTarget) state << QString("Target:%1").arg(QString::fromStdString(activeTarget.primary_label()));
        if (std::fabs(brightness) >= 1e-4 || std::fabs(contrast - 1.0) >= 1e-4) {
            state << QString("C:%1% B:%2%")
                         .arg((int)std::lround(contrast * 100))
                         .arg((int)std::lround(brightness * 100));
        }
        QString targetHint = (dsoCatalog && dsoCatalog->loaded()) ? "[T]arget · " : "";
        QString line = targetHint
                       + "[R]eset stack · [S]tretch · [F]ilter · [1/2] Contrast · [3/4] Bright · [0] Reset · [Space] Fit · [H]UD · [Q]uit   ("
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

        QString platePart;
        QColor plateCol(150, 210, 255, 225);
        if (plateSolution.valid) {
            platePart = QString("Sky %1 · FOV %2°×%3° (%4 stars)")
                .arg(formatRaDec(plateSolution.ra_deg, plateSolution.dec_deg))
                .arg(plateSolution.fov_w_deg, 0, 'f', 1)
                .arg(plateSolution.fov_h_deg, 0, 'f', 1)
                .arg(plateSolution.matched_stars);
        }

        QString targetPart;
        QColor targetCol(255, 184, 77);
        if (hasTarget) {
            QString tname = QString::fromStdString(activeTarget.short_label());
            if (plateSolution.valid) {
                auto pr = plateSolution.project_sky(activeTarget.ra_deg, activeTarget.dec_deg);
                if (pr.in_fov) {
                    targetPart = QString("Target %1 · IN FOV").arg(tname);
                    targetCol = QColor(100, 225, 130);
                } else {
                    targetPart = QString("Target %1 · %2 away").arg(tname).arg(formatAngle(pr.sep_deg));
                }
            } else if (!plateSolvingAvailable) {
                targetPart = QString("Target %1 · no star DB").arg(tname);
                targetCol = QColor(255, 120, 110);
            } else if (plateAttempted) {
                targetPart = QString("Target %1 · plate unsolved").arg(tname);
                targetCol = QColor(255, 145, 120);
            } else {
                targetPart = QString("Target %1 · waiting for solve").arg(tname);
            }
        }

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
        bool atLineStart = false;
        p.setFont(fHud);
        drawShadowText(p, x, ty, headline, headCol);
        x += fmH.horizontalAdvance(headline);

        p.setFont(fSub);
        QColor muted(220, 220, 226, 210);
        // Keep related values together when a HUD line wraps.
        auto drawFields = [&](const QString &text, const QColor &color) {
            for (const auto &field : text.split(" · ", Qt::SkipEmptyParts)) {
                QString part = atLineStart ? field : (" · " + field);
                if (!atLineStart && x + fmS.horizontalAdvance(part) > width() - 14) {
                    x = 14;
                    ty += fmS.lineSpacing();
                    part = field;
                }
                drawShadowText(p, x, ty, part, color);
                x += fmS.horizontalAdvance(part);
                atLineStart = false;
            }
        };

        // Line 1: stacked count + target info + sky location/FOV.
        drawFields(targetPart, targetCol);
        drawFields(platePart, plateCol);

        // Line 2: focus, alignment, timing, and queue details.
        if (!statsPart.isEmpty() || !statusLine.isEmpty() || !queuePart.isEmpty()) {
            x = 14;
            ty += fmS.lineSpacing();
            atLineStart = true;
            drawFields(statsPart, muted);
            drawFields(statusLine, isSlow ? QColor(255, 110, 100) : muted);
            drawFields(queuePart, muted);
        }
    }

    std::function<void()> onResetRequested;
    std::function<void(StretchMode)> onStretchChangedRequested;
    std::function<void(bool)> onFilterChangedRequested;
    std::function<void(const astro::DsoObject *)> onTargetChangedRequested;
    const astro::DsoCatalog *dsoCatalog = nullptr;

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

    bool plateSolvingAvailable = false;
    bool plateAttempted = false;
    astro::PlateSolution plateSolution;
    int displayBin = 1;

    bool hasTarget = false;
    astro::DsoObject activeTarget;

    bool searchOpen = false;
    QString searchQuery;
    std::vector<const astro::DsoObject *> searchResults;
    int searchSelected = 0;
    QRectF pickerCardRect;
    QRectF clearBtnRect;
    std::vector<QRectF> pickerRowRects;

    double userZoom = 1.0;
    QPointF panOffset{0, 0};
    bool dragging = false;
    QPointF lastMouse;
};
