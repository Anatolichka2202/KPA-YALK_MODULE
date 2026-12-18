#pragma once

#include <QPainter>
#include <QMouseEvent>
#include <QWheelEvent>
#include <QPainterPath>
#include <QWidget>

#include <algorithm>
#include <cmath>
#include <functional>
#include <optional>
#include <utility>

namespace brp::ui {

namespace palette {
inline const QColor panel3{"#0e1e2c"};
inline const QColor line{"#264257"};
inline const QColor lineSoft{"#1a3346"};
inline const QColor text{"#eaf4fb"};
inline const QColor muted{"#8ea6b7"};
inline const QColor dim{"#61788a"};
inline const QColor blue2{"#58a5ff"};
inline const QColor green{"#35cf79"};
inline const QColor red{"#ef5a5a"};
inline const QColor amber{"#e1ad46"};
inline const QColor cyan{"#61d5e8"};
}


class HistoryPlot final : public QWidget
{
public:
    struct NamedSeries {
        QString name;
        QVector<double> values;
    };
    struct BarStatistics {
        double mean;
        double minimum;
        double maximum;

        double halfRange() const { return (maximum - minimum) / 2.0; }
    };
    struct BarValue {
        QString name;
        double value = 0.0;
        bool valid = false;
        bool stale = false;
        QString address;
        std::optional<BarStatistics> statistics;
        bool interrupted = false;
    };
    struct TimedSeries {
        QString name;
        QVector<QPointF> points; // x — время от начала захвата по монотонным часам, y — исходный код M16.
        double nowSeconds = 0.0;
        double windowSeconds = 15.0;
        QVector<QPointF> reference;
        QString referenceName;
    };
    struct VoltageSeries {
        QVector<double> raw;
        QVector<double> averages;
        double before;
        double after;
        std::optional<double> tolerance;
    };

    explicit HistoryPlot(QWidget* parent = nullptr) : QWidget(parent)
    {
        setMinimumHeight(120);

    }

    void configure(QString title, QString unit, QString firstName, QString secondName = {})
    {
        title_ = std::move(title);
        unit_ = std::move(unit);
        firstName_ = std::move(firstName);
        secondName_ = std::move(secondName);
        update();
    }

    void setSeries(const QVector<double>& first, const QVector<double>& second = {},
                   const QVector<bool>& interruptions = {}, const QVector<double>& groupSeconds = {})
    {
        voltage_.reset();
        bars_.clear();
        named_.clear();
        timed_.reset();
        first_ = first;
        second_ = second;
        interruptions_ = interruptions;
        groupSeconds_ = groupSeconds;
        update();
    }

    void setFixedRange(double minimum, double maximum)
    {
        if (std::isfinite(minimum) && std::isfinite(maximum) && maximum > minimum)
            fixedRange_ = std::make_pair(minimum, maximum);
        else
            fixedRange_.reset();
        update();
    }

    void setNamedSeries(QVector<NamedSeries> series)
    {
        voltage_.reset();
        timed_.reset();
        bars_.clear();
        named_ = std::move(series);
        update();
    }

    void setTimedSeries(TimedSeries series)
    {
        voltage_.reset();
        interruptions_.clear();
        first_.clear();
        second_.clear();
        bars_.clear();
        named_.clear();
        timed_ = std::move(series);
        setProperty("brpTrendRawPoints", timed_->points.size());
        update();
    }

    // Столбцы показывают последний снимок M16/M8.
    // Каждый столбец соответствует отдельному адресу.
    void setBars(QVector<BarValue> bars)
    {
        voltage_.reset();
        interruptions_.clear();
        first_.clear();
        second_.clear();
        named_.clear();
        timed_.reset();
        bars_ = std::move(bars);
        update();
    }

    void setOperatorStyle(bool enabled)
    {
        operatorStyle_ = enabled;
        if (enabled) verticalZoom_ = 1.0;
        update();
    }

    void setSectionHeading() { sectionHeading_ = true; update(); }

    void setActiveBar(const QString& address)
    {
        if (address == activeBar_) return;
        activeBar_ = address;
        update();
    }

    const QString& activeBar() const noexcept { return activeBar_; }
    const QVector<BarValue>& bars() const noexcept { return bars_; }

    void setOverlayOpacity(double opacity)
    {
        overlayOpacity_ = opacity;
        update();
    }

    void onTimeZoom(std::function<void(int)> callback)
    {
        timeZoom_ = std::move(callback);
    }

    void onBarSelected(std::function<void(const QString&)> callback)
    {
        barSelected_ = std::move(callback);
    }

    void clear()
    {
        voltage_.reset();
        interruptions_.clear();
        first_.clear();
        second_.clear();
        named_.clear();
        bars_.clear();
        timed_.reset();
        update();
    }

    void setVoltageSeries(VoltageSeries series)
    {
        voltage_ = std::move(series);
        update();
    }

protected:
    void wheelEvent(QWheelEvent* event) override
    {
        if (!(event->modifiers() & Qt::ControlModifier) || event->angleDelta().y() == 0) {
            event->ignore();
            return;
        }
        if (operatorStyle_) { event->ignore(); return; }
        const int delta = event->angleDelta().y();
        if (timeZoom_) {
            timeZoom_(delta > 0 ? -1 : 1);
        } else {
            verticalZoom_ = std::clamp(verticalZoom_ * std::pow(2.0, delta / 240.0), 1.0, 32.0);
            update();
        }
        event->accept();
    }

    void mousePressEvent(QMouseEvent* event) override
    {
        const auto area = plotArea();
        if (event->button() == Qt::LeftButton && barSelected_ && !bars_.isEmpty()
            && area.contains(event->position())) {
            const auto index = std::min(bars_.size() - 1, static_cast<qsizetype>(
                (event->position().x() - area.left()) * bars_.size() / area.width()));
            const auto address = bars_[index].address;
            if (!address.isEmpty()) {
                barSelected_(address);
                event->accept();
                return;
            }
        }
        QWidget::mousePressEvent(event);
    }

    void paintEvent(QPaintEvent*) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        if (operatorStyle_) {
            p.setPen(QColor("#384852"));
            p.setBrush(QColor("#1d2a33"));
            p.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), 7, 7);
        } else {
            p.fillRect(rect(), palette::panel3);
        }

        p.setPen(palette::text);
        p.setFont(QFont(QStringLiteral("Segoe UI"), sectionHeading_ ? 12 : operatorStyle_ ? 10 : 9,
                        sectionHeading_ ? QFont::Bold : QFont::DemiBold));
        p.drawText(QRectF(12, 6, width() - 24, 20), Qt::AlignLeft | Qt::AlignVCenter, title_);

        const bool operatorBars = operatorStyle_ && !bars_.isEmpty();
        const auto area = operatorBars ? plotArea().adjusted(0, 16, 0, 0)
            : !bars_.isEmpty() ? plotArea() : plotArea(37);
        p.setPen(QPen(operatorStyle_ ? QColor("#384852") : palette::line, 1));
        p.drawRect(area);
        for (int tick = 1; tick < 4 && !operatorBars; ++tick) {
            const double y = area.top() + tick * area.height() / 4.0;
            p.setPen(QPen(operatorStyle_ ? QColor("#384852") : palette::lineSoft, 1, Qt::DashLine));
            p.drawLine(QPointF(area.left(), y), QPointF(area.right(), y));
        }
        if (voltage_ && !voltage_->raw.isEmpty()) {
            drawVoltageSeries(p, area, *voltage_);
            return;
        }

        if (timed_) {
            const auto& trend = *timed_;
            const double window = std::max(0.25, trend.windowSeconds);
            const double right = std::max(window, trend.nowSeconds);
            const double left = right - window;
            bool any = false;
            double low = 0.0, high = 0.0;
            const auto includeRange = [&](const QVector<QPointF>& points) {
                for (const auto& point : points) {
                    if (point.x() < left || point.x() > right || !std::isfinite(point.y())) continue;
                    if (!any) { low = high = point.y(); any = true; }
                    else { low = std::min(low, point.y()); high = std::max(high, point.y()); }
                }
            };
            includeRange(trend.points);
            includeRange(trend.reference);
            if (!any) {
                p.setPen(palette::dim);
                p.drawText(area, Qt::AlignCenter, QStringLiteral("Нет подтверждённых отсчётов"));
                return;
            }
            // Автомасштаб по амплитуде видимого окна. Сами отсчёты не меняются.
            const double centre = (low + high) / 2.0;
            const double minimumMargin = unit_ == QStringLiteral("В") ? 0.1 : 2.0;
            const double margin = std::max(minimumMargin, (high - low) * 0.15);
            if (high - low < minimumMargin) { low = centre - margin; high = centre + margin; }
            else { low -= margin; high += margin; }
            const auto ordinate = [&](double y) {
                return area.bottom() - (y - low) * area.height() / (high - low);
            };
            p.setFont(QFont(QStringLiteral("Segoe UI"), 8));
            for (int tick = 0; tick <= 4; ++tick) {
                const double value = low + (high - low) * tick / 4.0;
                const double y = ordinate(value);
                p.setPen(palette::muted);
                p.drawText(QRectF(0, y - 9, 46, 18), Qt::AlignRight | Qt::AlignVCenter,
                           QString::number(value, 'f', 1));
                const double x = area.left() + area.width() * tick / 4.0;
                p.setPen(palette::lineSoft);
                p.drawLine(QPointF(x, area.top()), QPointF(x, area.bottom()));
            }
            QVector<QLineF> lines;
            lines.reserve(int(area.width()) * 2);
            std::optional<QPointF> previousEnd;
            double previousTime = 0.0;
            int column = -1;
            const QPointF* first = nullptr;
            const QPointF* last = nullptr;
            double minimum = 0.0, maximum = 0.0;
            const auto xFor = [&](double second) {
                return area.left() + (second - left) * area.width() / window;
            };
            const auto mapPoint = [&](const QPointF& point) {
                return QPointF(xFor(point.x()), ordinate(point.y()));
            };
            const auto flushColumn = [&] {
                if (!first) return;
                const auto start = mapPoint(*first);
                if (previousEnd) lines.append(QLineF(*previousEnd, start));
                // У плотного участка сохраняем огибающую в каждом пикселе.
                // Отдельный вертикальный штрих избегает дорогой обводки самопересекающейся линии.
                if (maximum > minimum) {
                    const double x = area.left() + column + 0.5;
                    lines.append(QLineF(x, ordinate(maximum), x, ordinate(minimum)));
                } else if (!previousEnd) {
                    lines.append(QLineF(start, start + QPointF(1, 0)));
                }
                previousEnd = mapPoint(*last);
                first = nullptr;
            };
            for (const auto& point : trend.points) {
                if (point.x() < left || point.x() > right) continue;
                const bool valid = std::isfinite(point.y());
                if (!valid || (first && point.x() - previousTime > 0.5)) {
                    flushColumn();
                    previousEnd.reset();
                    if (!valid) continue;
                }
                const int nextColumn = int(xFor(point.x()) - area.left());
                if (nextColumn != column) flushColumn();
                if (!first) {
                    first = &point;
                    column = nextColumn;
                    minimum = maximum = point.y();
                } else {
                    minimum = std::min(minimum, point.y());
                    maximum = std::max(maximum, point.y());
                }
                last = &point;
                previousTime = point.x();
            }
            flushColumn();
            p.save();
            p.setClipRect(area.adjusted(1, 1, -1, -1));
            p.setRenderHint(QPainter::Antialiasing, false);
            const auto m16 = operatorStyle_ ? QColor("#a0c9bb") : palette::cyan;
            const QColor v7("#d2b595");
            p.setPen(QPen(m16, 0));
            p.drawLines(lines.constData(), lines.size());
            p.setPen(QPen(v7, 2));
            std::optional<QPointF> previous;
            for (const auto& point : trend.reference) {
                if (point.x() < left || point.x() > right || !std::isfinite(point.y())) { previous.reset(); continue; }
                const auto screen = mapPoint(point);
                if (previous && point.x() - previous->x() <= 1.0) p.drawLine(mapPoint(*previous), screen);
                p.drawPoint(screen);
                previous = point;
            }
            p.restore();
            drawAxis(p, area, left, right, true);
            if (operatorStyle_) {
                QVector<LegendKey> keys;
                if (!trend.name.isEmpty()) keys.append({trend.name, m16});
                if (!trend.referenceName.isEmpty()) keys.append({trend.referenceName, v7});
                drawLegend(p, area, keys);
            } else {
                drawLegend(p, area, {{QStringLiteral("Код M16"), m16}});
                p.setPen(palette::muted);
                p.drawText(QRectF(area.right() - 195, 6, 185, 20), Qt::AlignRight,
                           QStringLiteral("%1 · %2 точек").arg(trend.name).arg(trend.points.size()));
            }
            return;
        }

        if (!bars_.isEmpty()) {
            // Шкала от нуля, отдельный столбец для каждого канала.
            const double maximum = [&] {
                double value = 1.0;
                for (const auto& bar : bars_)
                    if (bar.valid && std::isfinite(bar.value))
                        value = std::max(value, bar.value);
                return operatorStyle_ ? 1023.0 : std::max(1023.0, value) / verticalZoom_;
            }();
            const QRectF plot(area.left(), area.top() + 4, area.width(),
                              std::max(20.0, area.height() - 29));
            p.setFont(QFont(QStringLiteral("Segoe UI"), 8));
            const int intervals = operatorStyle_ && plot.height() < 4 * (p.fontMetrics().height() + 2) ? 2 : 4;
            for (int tick = 0; tick <= intervals; ++tick) {
                const double value = maximum * tick / intervals;
                const double y = plot.bottom() - plot.height() * tick / intervals;
                p.setPen(operatorStyle_ ? QColor("#384852") : palette::lineSoft);
                p.drawLine(QPointF(plot.left(), y), QPointF(plot.right(), y));
                p.setPen(palette::muted);
                p.drawText(QRectF(0, y - 8, 46, 16), Qt::AlignRight | Qt::AlignVCenter,
                           QString::number(value, 'f', 0));
            }
            const double slot = plot.width() / bars_.size();
            for (int i = 0; i < bars_.size(); ++i) {
                const auto& bar = bars_[i];
                const bool valid = bar.valid && std::isfinite(bar.value);
                const bool active = operatorStyle_ && !activeBar_.isEmpty() && bar.address == activeBar_;
                const QColor color = valid
                    ? (bar.stale ? palette::dim : operatorStyle_ ? QColor(active ? "#a0c9bb" : "#789bad") : QColor::fromHsv((205 + 53 * (i % 6)) % 360, 145, 247))
                    : palette::dim;
                const double width = std::max(2.0, std::min(slot * .64, 100.0));
                const double centre = plot.left() + (i + .5) * slot;
                const auto yFor = [&](double value) {
                    return plot.bottom() - std::clamp(value / maximum, 0.0, 1.0) * plot.height();
                };
                const double top = valid ? yFor(bar.value) : plot.bottom();
                if (operatorStyle_) {
                    const QRectF slotRect(centre - width * .5, plot.top(), width, plot.height());
                    if (active) {
                        p.setPen(QPen(QColor("#668c82"), 1));
                        p.setBrush(QColor("#293e43"));
                        p.drawRoundedRect(slotRect.adjusted(-4, -2, 4, 24), 4, 4);
                    }
                    p.fillRect(slotRect, QColor("#26353e"));
                    if (bar.interrupted)
                        p.fillRect(slotRect, QBrush(QColor(210, 181, 149, 100), Qt::BDiagPattern));
                }
                // Широкая подложка среднего и узкий столбец текущего кода
                // используют одинаковую геометрию в обоих режимах просмотра.
                if (bar.statistics && overlayOpacity_ > 0.0 && (valid || !operatorStyle_)) {
                    const auto& stats = *bar.statistics;
                    QColor meanColor = operatorStyle_ ? color : palette::cyan;
                    meanColor.setAlphaF(overlayOpacity_ * (bar.stale ? .45 : 1.0));
                    const double meanY = yFor(stats.mean);
                    p.fillRect(QRectF(centre - width * .5, meanY, width, plot.bottom() - meanY), meanColor);
                }
                if (valid) {
                    const double halfWidth = width * .22;
                    p.fillRect(QRectF(centre - halfWidth, top, halfWidth * 2, plot.bottom() - top), color);
                    // Видимый короткий штрих отличает полученный ноль от отсутствия данных.
                    if (operatorStyle_) {
                        p.setPen(QPen(color, 1));
                        p.drawLine(QPointF(centre - halfWidth, top), QPointF(centre + halfWidth, top));
                    }
                }
                if (bar.statistics && overlayOpacity_ > 0.0 && (valid || !operatorStyle_)) {
                    const auto& stats = *bar.statistics;
                    p.save();
                    if (bar.stale) p.setOpacity(.45);
                    p.setPen(QPen(operatorStyle_ ? QColor("#92a5b0") : palette::amber, operatorStyle_ ? 1 : 2));
                    const auto halfRange = yFor(stats.halfRange());
                    p.drawLine(QPointF(centre - width * .5, halfRange),
                               QPointF(centre + width * .5, halfRange));
                    const double peakX = centre + width * .41;
                    p.setPen(QPen(operatorStyle_ ? QColor("#b1c1c8") : palette::text, 1));
                    p.drawLine(QPointF(peakX, yFor(stats.maximum)), QPointF(peakX, yFor(stats.minimum)));
                    for (const double peak : {stats.minimum, stats.maximum})
                        p.drawLine(QPointF(peakX - 3, yFor(peak)), QPointF(peakX + 3, yFor(peak)));
                    p.restore();
                }
                p.setPen(active ? QColor("#a0c9bb") : valid ? palette::text : QColor("#92a5b0"));
                const QRectF valueRect(plot.left() + i * slot,
                                       operatorStyle_ ? plot.top() - 19 : top - 21, slot, 18);
                p.drawText(valueRect, Qt::AlignCenter,
                           valid ? QString::number(bar.value, 'f', 0) : QStringLiteral("—"));
                const QString label = p.fontMetrics().elidedText(bar.name, Qt::ElideRight,
                                                 std::max(20, int(slot - 6)));
                p.drawText(QRectF(plot.left() + i * slot, plot.bottom() + 2, slot, 18),
                           Qt::AlignCenter, label);
                if (operatorStyle_) {
                    const auto quality = bar.interrupted ? QColor("#d2b595")
                        : valid ? QColor("#567168") : QColor("#384852");
                    p.setPen(QPen(quality, 3, bar.interrupted ? Qt::DashLine : Qt::SolidLine, Qt::RoundCap));
                    p.drawLine(QPointF(centre - width * .40, plot.bottom() + 22),
                               QPointF(centre + width * .40, plot.bottom() + 22));
                }
            }
            return;
        }

        auto count = std::max(first_.size(), second_.size());
        for (const auto& series : named_) count = std::max(count, series.values.size());
        const bool timedGroups = count > 1 && groupSeconds_.size() == count && groupSeconds_.back() > groupSeconds_.front();
        const double xStart = timedGroups ? groupSeconds_.front() : 1.0;
        const double xEnd = timedGroups ? groupSeconds_.back() : double(count);
        const auto xForIndex = [&](qsizetype index) {
            if (count <= 1) return area.center().x();
            const auto value = timedGroups ? groupSeconds_[index] : double(index + 1);
            return area.left() + (value - xStart) * area.width() / (xEnd - xStart);
        };

        if (!interruptions_.isEmpty()) {
            p.save();
            p.setClipRect(area);
            const double step = area.width() / std::max<qsizetype>(1, interruptions_.size() - 1);
            for (qsizetype index = 0; index < interruptions_.size(); ++index) {
                if (!interruptions_[index]) continue;
                const double width = std::max(2.0, step);
                const double x = index < count ? xForIndex(index) : area.left() + index * step;
                const QRectF part(x - width * .5, area.top(), width, area.height());
                p.fillRect(part, QColor(210, 181, 149, 35));
                p.fillRect(part, QBrush(QColor(210, 181, 149, 90), Qt::BDiagPattern));
            }
            p.restore();
        }
        QVector<double> finite;
        for (double value : first_) if (std::isfinite(value)) finite.push_back(value);
        for (double value : second_) if (std::isfinite(value)) finite.push_back(value);
        for (const auto& series : named_)
            for (double value : series.values) if (std::isfinite(value)) finite.push_back(value);
        if (finite.isEmpty()) {
            p.setPen(palette::dim);
            p.setFont(QFont(QStringLiteral("Segoe UI"), 9));
            p.drawText(area, Qt::AlignCenter, interruptions_.contains(true)
                ? QStringLiteral("Нет данных") : QStringLiteral("Ожидание измерения"));
            return;
        }

        const auto mm = std::minmax_element(finite.begin(), finite.end());
        double lo = *mm.first;
        double hi = *mm.second;
        if (fixedRange_) {
            lo = fixedRange_->first;
            hi = fixedRange_->second;
        } else {
            const double pad = std::max((hi - lo) * .15, std::max(.001, std::abs(hi) * .01));
            lo -= pad;
            hi += pad;
        }
        if (!(hi > lo)) hi = lo + 1.0;
        hi = lo + (hi - lo) / verticalZoom_;

        const auto yFor = [&](double value) {
            return area.bottom() - (value - lo) / (hi - lo) * area.height();
        };

        p.setFont(QFont(QStringLiteral("Segoe UI"), 7));
        const auto axisIntervals = std::clamp(int(area.height() / (p.fontMetrics().height() + 2)), 1, 4);
        for (int tick = 0; tick <= axisIntervals; ++tick) {
            const double value = lo + (hi - lo) * tick / axisIntervals;
            const double y = yFor(value);
            p.setPen(palette::muted);
            p.drawText(QRectF(0, y - 8, 46, 16), Qt::AlignRight | Qt::AlignVCenter,
                       QString::number(value, 'f', unit_ == QStringLiteral("А") ? 3 : 2));
        }

        const auto drawSeries = [&](const QVector<double>& values, const QColor& color) {
            if (values.isEmpty()) return;
            QPainterPath path;
            bool started = false;
            for (int i = 0; i < values.size(); ++i) {
                if (!std::isfinite(values[i])) { started = false; continue; }
                const QPointF point(xForIndex(i), yFor(values[i]));
                if (!started) { path.moveTo(point); started = true; }
                else path.lineTo(point);
            }
            p.save();
            p.setClipRect(area);
            p.setPen(QPen(color, 2));
            p.drawPath(path);
            p.restore();
        };
        const auto firstColor = operatorStyle_ ? QColor("#a0c9bb") : palette::blue2;
        const auto secondColor = operatorStyle_ ? QColor("#d2b595") : palette::cyan;
        drawSeries(first_, firstColor);
        drawSeries(second_, secondColor);
        int legendRight = width() - 12;
        p.setFont(QFont(QStringLiteral("Segoe UI"), 8));
        for (int i = 0; i < named_.size(); ++i) {
            const auto color = QColor::fromHsv((207 + 137 * (i % 360)) % 360, 135, 247);
            drawSeries(named_[i].values, color);
            if (legendRight < width() / 2) continue;
            const auto name = p.fontMetrics().elidedText(named_[i].name, Qt::ElideRight, 110);
            const int width = p.fontMetrics().horizontalAdvance(name) + 10;
            legendRight -= width;
            p.setPen(color);
            p.drawText(QRectF(legendRight, 6, width, 18), Qt::AlignRight | Qt::AlignVCenter, name);
        }

        drawAxis(p, area, xStart, xEnd, timedGroups);
        QVector<LegendKey> keys;
        if (!first_.isEmpty()) keys.append({firstName_.isEmpty() ? QStringLiteral("Отсчёты") : firstName_, firstColor});
        if (!second_.isEmpty() && !secondName_.isEmpty()) keys.append({secondName_, secondColor});
        if (interruptions_.contains(true)) keys.append({QStringLiteral("Пропуск M16"), QColor("#d2b595"),
            Qt::NoPen, Qt::BDiagPattern});
        drawLegend(p, area, keys);
    }

private:
    struct LegendKey {
        QString name;
        QColor color;
        Qt::PenStyle style = Qt::SolidLine;
        Qt::BrushStyle fill = Qt::NoBrush;
    };

    void drawAxis(QPainter& painter, const QRectF& area, double first, double last, bool seconds) const
    {
        painter.setFont(QFont(QStringLiteral("Segoe UI"), 8));
        painter.setPen(palette::muted);
        const int divisions = last > first ? std::clamp(int(area.width() / 85), 1, 5) : 1;
        for (int i = 0; i <= divisions; ++i) {
            if (i && last <= first) break;
            const double x = area.left() + area.width() * i / divisions;
            const double value = first + (last - first) * i / divisions;
            const auto label = seconds ? QStringLiteral("%1 с").arg(value, 0, 'f', last - first < 1.0 ? 2 : 1)
                                       : QStringLiteral("№ %1").arg(qRound(value));
            painter.drawLine(QPointF(x, area.bottom()), QPointF(x, area.bottom() + 3));
            const double left = std::clamp(x - 31.0, 0.0, std::max(0.0, width() - 62.0));
            painter.drawText(QRectF(left, area.bottom() + 3, 62, 14), Qt::AlignCenter, label);
        }
    }

    void drawLegend(QPainter& painter, const QRectF& area, const QVector<LegendKey>& keys) const
    {
        painter.setFont(QFont(QStringLiteral("Segoe UI"), 8));
        double left = area.left();
        const double y = area.bottom() + 26;
        for (const auto& key : keys) {
            const auto labelWidth = painter.fontMetrics().horizontalAdvance(key.name);
            if (left + labelWidth + 22 > width() - 4) break;
            if (key.fill == Qt::BDiagPattern) {
                painter.fillRect(QRectF(left, y - 4, 14, 8), QBrush(key.color, key.fill));
            } else if (key.style == Qt::NoPen) {
                painter.setPen(Qt::NoPen);
                painter.setBrush(key.color);
                painter.drawEllipse(QPointF(left + 7, y), 3, 3);
            } else {
                painter.setPen(QPen(key.color, 2, key.style));
                painter.drawLine(QPointF(left, y), QPointF(left + 14, y));
            }
            painter.setPen(palette::text);
            painter.drawText(QRectF(left + 19, y - 8, labelWidth + 3, 16), Qt::AlignVCenter, key.name);
            left += labelWidth + 35;
        }
    }

    void drawVoltageSeries(QPainter& painter, const QRectF& area, const VoltageSeries& series) const
    {
        const auto [low, high] = std::minmax_element(series.raw.cbegin(), series.raw.cend());
        const double tolerance = series.tolerance.value_or(0);
        const double lower = std::max(series.before, series.after) - tolerance;
        const double upper = std::min(series.before, series.after) + tolerance;
        double lo = std::min({*low, lower, series.before, series.after});
        double hi = std::max({*high, upper, series.before, series.after});
        const double padding = std::max(0.002, (hi - lo) * 0.1);
        lo -= padding;
        hi += padding;
        const auto y = [&](double voltage) { return area.bottom() - (voltage - lo) * area.height() / (hi - lo); };
        const auto x = [&](double index) { return area.left() + (index + 0.5) * area.width() / series.raw.size(); };
        painter.setFont(QFont(QStringLiteral("Segoe UI"), 8));
        // Шкала короткого графика оставляет место для всех подписей делений.
        const auto intervals = std::clamp(int(area.height() / (painter.fontMetrics().height() + 2)), 1, 4);
        for (int tick = 0; tick <= intervals; ++tick) {
            const double value = lo + (hi - lo) * tick / intervals;
            painter.setPen(palette::muted);
            painter.drawText(QRectF(0, y(value) - 8, 47, 16), Qt::AlignRight | Qt::AlignVCenter,
                QString::number(value, 'f', 3));
        }
        painter.save();
        painter.setClipRect(area);
        const auto horizontal = [&](double value, const QColor& color, Qt::PenStyle style) {
            painter.setPen(QPen(color, 1.2, style));
            painter.drawLine(QPointF(area.left(), y(value)), QPointF(area.right(), y(value)));
        };
        if (series.tolerance) {
            const auto limitColor = operatorStyle_ ? QColor("#aa9277") : QColor("#ff9d42");
            horizontal(lower, limitColor, Qt::DashLine);
            horizontal(upper, limitColor, Qt::DashLine);
        }
        const auto rawColor = operatorStyle_ ? QColor("#789bad") : palette::blue2;
        const auto averageColor = operatorStyle_ ? QColor("#a0c9bb") : palette::cyan;
        const auto referenceColor = operatorStyle_ ? QColor("#d2b595") : palette::amber;
        horizontal(series.before, referenceColor, Qt::DashLine);
        horizontal(series.after, referenceColor, Qt::DotLine);
        painter.setPen(QPen(rawColor, 1));
        QPainterPath raw;
        raw.moveTo(x(0), y(series.raw.front()));
        for (qsizetype i = 1; i < series.raw.size(); ++i) raw.lineTo(x(i), y(series.raw[i]));
        painter.drawPath(raw);
        if (!series.averages.isEmpty()) {
            const double windowWidth = area.width() / series.averages.size();
            QPainterPath mean;
            mean.moveTo(area.left(), y(series.averages.front()));
            for (qsizetype index = 0; index < series.averages.size(); ++index) {
                const double left = area.left() + windowWidth * index;
                mean.lineTo(left, y(series.averages[index]));
                mean.lineTo(left + windowWidth, y(series.averages[index]));
            }
            painter.setPen(QPen(averageColor, 2));
            painter.drawPath(mean);
        }
        bool outsideBand = false;
        if (series.tolerance) {
            painter.setPen(Qt::NoPen);
            painter.setBrush(palette::red);
            for (qsizetype i = 0; i < series.raw.size(); ++i) {
                if (series.raw[i] < lower || series.raw[i] > upper) {
                    painter.drawEllipse(QPointF(x(i), y(series.raw[i])), 3, 3);
                    outsideBand = true;
                }
            }
        }
        painter.restore();
        drawAxis(painter, area, 1, series.raw.size(), false);
        QVector<LegendKey> keys{{QStringLiteral("Отсчёты"), rawColor}};
        if (!series.averages.isEmpty()) keys.append({QStringLiteral("Среднее ×16"), averageColor});
        keys.append({QStringLiteral("В7"), referenceColor, Qt::DashLine});
        if (series.tolerance) {
            keys.append({QStringLiteral("Допуск"), operatorStyle_ ? QColor("#aa9277") : QColor("#ff9d42"), Qt::DashLine});
        }
        if (outsideBand) keys.append({QStringLiteral("Отсчёт вне полосы"), palette::red, Qt::NoPen});
        drawLegend(painter, area, keys);
    }

    bool operatorStyle_ = false;
    bool sectionHeading_ = false;
    double overlayOpacity_ = .45;
    double verticalZoom_ = 1.0;
    std::function<void(int)> timeZoom_;
    QRectF plotArea(int bottomMargin = 16) const
    {
        return {52.0, 32.0, static_cast<double>(std::max(20, width() - 66)),
                static_cast<double>(std::max(20, height() - 32 - bottomMargin))};
    }

    std::function<void(const QString&)> barSelected_;
    QString title_, unit_, firstName_, secondName_;
    QVector<double> first_, second_;
    QVector<double> groupSeconds_;
    QVector<NamedSeries> named_;
    QVector<BarValue> bars_;
    QString activeBar_;
    QVector<bool> interruptions_;
    std::optional<std::pair<double, double>> fixedRange_;
    std::optional<TimedSeries> timed_;
    std::optional<VoltageSeries> voltage_;
};


} // namespace brp::ui
