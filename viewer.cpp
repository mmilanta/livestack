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
#include <QPixmap>
#include <QPointF>
#include <QSocketNotifier>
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
                resetView();
                break;
            case Qt::Key_R:
                if (!e->isAutoRepeat()) requestStackReset();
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

    void requestStackReset() {
        const char msg[] = "{\"cmd\":\"reset\"}\n";
        ssize_t unused = ::write(STDOUT_FILENO, msg, sizeof(msg) - 1);
        (void)unused;
        statusLine = "resetting…";
        wasMiss = false;
        isSlow = false;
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

    void drawShadowText(QPainter &p, int x, int y, const QString &text, const QColor &col) {
        p.setPen(QColor(0, 0, 0, 210));
        p.drawText(x + 1, y + 1, text);
        p.setPen(col);
        p.drawText(x, y, text);
    }

    void drawShortcutHint(QPainter &p) {
        QString tone;
        if (std::fabs(brightness) >= 1e-4 || std::fabs(contrast - 1.0) >= 1e-4) {
            tone = QString("  [C:%1% B:%2%]")
                       .arg((int)std::lround(contrast * 100))
                       .arg((int)std::lround(brightness * 100));
        }
        QString line = "F Fit · R Reset stack · 1/2 Contrast · 3/4 Bright · 0 Tone · H HUD · Q Quit" + tone;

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
        } else if (type == "incoming" || type == "stacking") {
            isBusy = true;
            incomingName = o.value("file").toString();
            queuedCount = o.value("queued").toInt(0);
            update();
        } else if (type == "frame") {
            isBusy = false;
            incomingName.clear();
            stackCount = o.value("count").toInt();
            queuedCount = o.value("queued").toInt(0);
            stars = o.value("stars").toInt();
            fwhm = o.value("fwhm").toDouble();
            focusText = o.value("focus").toString();
            statusLine = o.value("status").toString();
            isSlow = o.value("slow").toBool();
            wasMiss = o.value("reset").toBool() || o.value("missed").toBool();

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
            isBusy = false;
            incomingName.clear();
            queuedCount = o.value("queued").toInt(0);
            if (o.contains("missed")) wasMiss = o.value("missed").toBool();
            if (o.contains("status")) statusLine = o.value("status").toString();
            if (o.contains("slow")) isSlow = o.value("slow").toBool();
            update();
        } else if (type == "reset") {
            rawMainImage = QImage();
            mainPixmap = QPixmap();
            stackCount = 0;
            queuedCount = o.value("queued").toInt(0);
            stars = 0;
            fwhm = 0.0;
            focusText.clear();
            isSlow = false;
            wasMiss = false;
            isBusy = false;
            incomingName.clear();
            statusLine.clear();
            waitingText = o.value("text").toString("Stack reset — waiting for next image…");
            setWindowTitle("LiveStack — Waiting");
            resetView();
        } else if (type == "quit") {
            close();
        }
    }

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

    QByteArray inBuf;
    QSocketNotifier *notifier = nullptr;
};

int main(int argc, char **argv) {
    QApplication app(argc, argv);
    app.setApplicationName("LiveStack");
    LiveStackWindow win;
    win.show();
    return app.exec();
}
