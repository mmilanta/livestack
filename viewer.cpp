#include <QApplication>
#include <QColor>
#include <QFont>
#include <QFontMetrics>
#include <QImage>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPixmap>
#include <QPointF>
#include <QSocketNotifier>
#include <QTimer>
#include <QWheelEvent>
#include <QWidget>

#include <algorithm>
#include <cmath>
#include <fcntl.h>
#include <unistd.h>

class LiveStackWindow : public QWidget {
public:
    LiveStackWindow() {
        setWindowTitle("LiveStack");
        resize(1280, 820);
        setAttribute(Qt::WA_OpaquePaintEvent);
        setMouseTracking(true);

        // Pulse animation timer for the "+ stacking..." indicator
        animTimer = new QTimer(this);
        animTimer->setInterval(80);
        connect(animTimer, &QTimer::timeout, this, [this]() {
            if (isBusy) {
                pulsePhase += 0.22;
                update();
            }
        });
        animTimer->start();

        // Non-blocking stdin JSON-lines reader
        int flags = fcntl(STDIN_FILENO, F_GETFL, 0);
        if (flags != -1) fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK);
        notifier = new QSocketNotifier(STDIN_FILENO, QSocketNotifier::Read, this);
        connect(notifier, &QSocketNotifier::activated, this, [this]() { readStdin(); });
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
            // Subtle empty state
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
        if (isBusy) {
            drawIncomingCard(p);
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
            case Qt::Key_F:
            case Qt::Key_R:
                resetView();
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
        QImage adj = rawMainImage.convertToFormat(QImage::Format_RGB888);
        const int h = adj.height();
        const int w3 = adj.width() * 3;
        for (int y = 0; y < h; ++y) {
            unsigned char *row = adj.scanLine(y);
            for (int x = 0; x < w3; ++x) row[x] = lut[row[x]];
        }
        mainPixmap = QPixmap::fromImage(adj);
        update();
    }

    void drawShortcutHint(QPainter &p) {
        QString tone;
        if (std::fabs(brightness) >= 1e-4 || std::fabs(contrast - 1.0) >= 1e-4) {
            tone = QString("   [C:%1% B:%2% · 0 reset]")
                       .arg((int)std::lround(contrast * 100))
                       .arg((int)std::lround(brightness * 100));
        }
        QString line1 = "Scroll/+/- Zoom  ·  Drag Pan  ·  F Fit  ·  H Hide HUD  ·  Q Quit";
        QString line2 = "1/2 Contrast  ·  3/4 Brightness  ·  0 Reset tone" + tone;

        QFont f("Monospace", 9);
        QFontMetrics fm(f);
        int padX = 12, padY = 8;
        int w = std::max(fm.horizontalAdvance(line1), fm.horizontalAdvance(line2)) + padX * 2;
        int h = fm.height() * 2 + 4 + padY * 2;
        QRectF box(16, height() - h - 16, w, h);

        QPainterPath path;
        path.addRoundedRect(box, 9, 9);
        p.fillPath(path, QColor(12, 12, 16, 185));
        p.setPen(QPen(QColor(255, 255, 255, 28), 1.0));
        p.drawPath(path);

        p.setFont(f);
        p.setPen(QColor(170, 170, 180));
        p.drawText((int)(box.left() + padX), (int)(box.top() + padY + fm.ascent()), line1);
        p.drawText((int)(box.left() + padX), (int)(box.top() + padY + fm.height() + 4 + fm.ascent()), line2);
    }

    void drawTopLeftHud(QPainter &p) {
        QString headline;
        QColor dotColor(140, 140, 150);
        if (stackCount <= 0 && mainPixmap.isNull()) {
            headline = "Waiting for images";
        } else if (stackCount <= 0) {
            headline = "Live raw (0 stacked)";
            dotColor = QColor(235, 95, 85);
        } else if (stackCount == 1) {
            headline = wasReset ? "1 stacked · new angle" : "1 stacked";
            dotColor = QColor(245, 180, 75);
        } else {
            headline = QString("%1 stacked").arg(stackCount);
            dotColor = QColor(95, 215, 125);
        }

        QString sub;
        if (stars > 0) {
            sub = QString("%1 stars · FWHM %2").arg(stars).arg(fwhm, 0, 'f', 1);
        }
        if (!statusLine.isEmpty()) {
            sub = sub.isEmpty() ? statusLine : (sub + "  ·  " + statusLine);
        }

        QFont fTitle("Monospace", 12, QFont::DemiBold);
        QFont fSub("Monospace", 9);
        QFontMetrics fmT(fTitle);
        QFontMetrics fmS(fSub);

        int padX = 14, padY = 10;
        int dotD = 9;
        int textW = fmT.horizontalAdvance(headline);
        if (!sub.isEmpty()) textW = std::max(textW, fmS.horizontalAdvance(sub));
        int boxW = padX * 2 + dotD + 10 + textW;
        int boxH = padY * 2 + fmT.height() + (sub.isEmpty() ? 0 : (4 + fmS.height()));

        QRectF box(16, 16, boxW, boxH);
        QPainterPath path;
        path.addRoundedRect(box, 10, 10);
        p.fillPath(path, QColor(12, 12, 16, 210));
        p.setPen(QPen(isSlow ? QColor(235, 85, 75, 180) : QColor(255, 255, 255, 35), 1.0));
        p.drawPath(path);

        // Status dot
        p.setPen(Qt::NoPen);
        p.setBrush(dotColor);
        p.drawEllipse(QPointF(box.left() + padX + dotD * 0.5, box.top() + padY + fmT.ascent() * 0.55),
                      dotD * 0.5, dotD * 0.5);

        int tx = (int)(box.left() + padX + dotD + 10);
        int ty = (int)(box.top() + padY + fmT.ascent());
        p.setFont(fTitle);
        p.setPen(QColor(242, 240, 245));
        p.drawText(tx, ty, headline);

        if (!sub.isEmpty()) {
            p.setFont(fSub);
            p.setPen(isSlow ? QColor(245, 115, 105) : QColor(168, 168, 178));
            p.drawText(tx, ty + 4 + fmS.ascent(), sub);
        }
    }

    void drawIncomingCard(QPainter &p) {
        const int cardW = 248;
        const int thumbW = 228;
        const int thumbH = 152;
        const int pad = 10;
        const int footerH = 38;
        const int cardH = pad + thumbH + footerH + pad;

        QRectF card(width() - cardW - 18, height() - cardH - 18, cardW, cardH);
        QPainterPath path;
        path.addRoundedRect(card, 12, 12);
        p.fillPath(path, QColor(14, 14, 19, 232));

        double pulse = 0.5 + 0.5 * std::sin(pulsePhase);
        QColor accent = hasThumb ? QColor(95, 215, 125) : QColor(245, 180, 75);
        QColor borderCol = accent;
        borderCol.setAlpha((int)(110 + 115 * pulse));
        p.setPen(QPen(borderCol, 1.5));
        p.drawPath(path);

        // Thumbnail preview area
        QRectF thumbRect(card.left() + pad, card.top() + pad, thumbW, thumbH);
        QPainterPath tpath;
        tpath.addRoundedRect(thumbRect, 7, 7);
        p.save();
        p.setClipPath(tpath);
        p.fillRect(thumbRect, QColor(22, 22, 28));
        if (!incomingThumb.isNull()) {
            QSizeF scaled = QSizeF(incomingThumb.size()).scaled(thumbRect.size(), Qt::KeepAspectRatioByExpanding);
            QRectF imgDst(thumbRect.center().x() - scaled.width() * 0.5,
                          thumbRect.center().y() - scaled.height() * 0.5,
                          scaled.width(), scaled.height());
            p.drawPixmap(imgDst, incomingThumb, QRectF(incomingThumb.rect()));
        } else {
            QFont f("Monospace", 10);
            p.setFont(f);
            p.setPen(QColor(155, 155, 165));
            p.drawText(thumbRect, Qt::AlignCenter, "New photo\ndecoding…");
        }
        p.restore();

        // Pulsing dot + "+ stacking..." label
        int dotR = 4;
        QPointF dotPos(card.left() + pad + dotR + 2, thumbRect.bottom() + 17);
        QColor dotCol = accent;
        dotCol.setAlpha((int)(130 + 125 * pulse));
        p.setPen(Qt::NoPen);
        p.setBrush(dotCol);
        p.drawEllipse(dotPos, dotR, dotR);

        QFont fLabel("Monospace", 10, QFont::DemiBold);
        p.setFont(fLabel);
        p.setPen(QColor(245, 245, 248));
        p.drawText((int)(dotPos.x() + 10), (int)(dotPos.y() + 4), busyLabel);

        if (!incomingName.isEmpty()) {
            QFont fFile("Monospace", 8);
            p.setFont(fFile);
            p.setPen(QColor(150, 150, 160));
            QFontMetrics fm(fFile);
            QString elided = fm.elidedText(incomingName, Qt::ElideMiddle, thumbW - 4);
            p.drawText((int)(card.left() + pad + 2), (int)(thumbRect.bottom() + 34), elided);
        }
    }

    void readStdin() {
        char buf[8192];
        while (true) {
            ssize_t n = ::read(STDIN_FILENO, buf, sizeof(buf));
            if (n > 0) {
                inBuf.append(buf, (int)n);
            } else if (n == 0) {
                // Parent closed stdin -> exit cleanly
                notifier->setEnabled(false);
                close();
                return;
            } else {
                break;
            }
        }
        int nl;
        while ((nl = inBuf.indexOf('\n')) != -1) {
            QByteArray line = inBuf.left(nl).trimmed();
            inBuf.remove(0, nl + 1);
            if (!line.isEmpty()) handleMessage(line);
        }
    }

    void handleMessage(const QByteArray &line) {
        QJsonParseError err;
        QJsonDocument doc = QJsonDocument::fromJson(line, &err);
        if (err.error != QJsonParseError::NoError || !doc.isObject()) return;
        QJsonObject o = doc.object();
        QString type = o.value("type").toString();

        if (type == "waiting") {
            waitingText = o.value("text").toString();
            setWindowTitle("LiveStack — Waiting");
            update();
        } else if (type == "incoming") {
            // Instant notification the moment a new photo lands on disk
            isBusy = true;
            hasThumb = false;
            incomingThumb = QPixmap();
            incomingName = o.value("file").toString();
            busyLabel = "New photo · + stacking…";
            update();
        } else if (type == "stacking") {
            // Decoded candidate preview is ready while Siril stacks it
            isBusy = true;
            incomingName = o.value("file").toString();
            busyLabel = "+ stacking…";
            QString thumbPath = o.value("thumb").toString();
            if (!thumbPath.isEmpty()) {
                QImage img(thumbPath);
                if (!img.isNull()) {
                    incomingThumb = QPixmap::fromImage(
                        img.scaled(460, 310, Qt::KeepAspectRatio, Qt::SmoothTransformation)
                    );
                    hasThumb = true;
                }
            }
            update();
        } else if (type == "frame") {
            // Done stacking (or reset to latest) -> hide the "+ stacking" card and show result!
            isBusy = false;
            hasThumb = false;
            incomingThumb = QPixmap();
            stackCount = o.value("count").toInt();
            stars = o.value("stars").toInt();
            fwhm = o.value("fwhm").toDouble();
            statusLine = o.value("status").toString();
            isSlow = o.value("slow").toBool();
            wasReset = o.value("reset").toBool();

            QString imgPath = o.value("image").toString();
            if (!imgPath.isEmpty()) {
                QImage img(imgPath);
                if (!img.isNull()) {
                    rawMainImage = img;
                    rebuildAdjustedPixmap();
                }
            }
            QString title = (stackCount > 0)
                ? QString("LiveStack — %1 stacked%2").arg(stackCount).arg(isSlow ? " [SLOW]" : "")
                : "LiveStack";
            setWindowTitle(title);
            update();
        } else if (type == "idle") {
            // Frame skipped (e.g. --max-misses > 1) -> dismiss "+ stacking" card
            isBusy = false;
            hasThumb = false;
            incomingThumb = QPixmap();
            if (o.contains("status")) statusLine = o.value("status").toString();
            if (o.contains("slow")) isSlow = o.value("slow").toBool();
            update();
        } else if (type == "quit") {
            close();
        }
    }

    QImage rawMainImage;
    QPixmap mainPixmap;
    QPixmap incomingThumb;
    double brightness = 0.0;
    double contrast = 1.0;
    QString waitingText;
    QString statusLine;
    QString incomingName;
    QString busyLabel = "+ stacking…";
    int stackCount = 0;
    int stars = 0;
    double fwhm = 0.0;
    bool isSlow = false;
    bool wasReset = false;
    bool isBusy = false;
    bool hasThumb = false;
    bool showHud = true;

    double userZoom = 1.0;
    QPointF panOffset{0, 0};
    bool dragging = false;
    QPointF lastMouse;
    double pulsePhase = 0.0;

    QByteArray inBuf;
    QSocketNotifier *notifier = nullptr;
    QTimer *animTimer = nullptr;
};

int main(int argc, char **argv) {
    QApplication app(argc, argv);
    app.setApplicationName("LiveStack");
    LiveStackWindow win;
    win.show();
    return app.exec();
}
