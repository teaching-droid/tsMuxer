// Copyright 2026 teaching-droid (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef CHECKBOXEDHEADERVIEW_H
#define CHECKBOXEDHEADERVIEW_H

#include <QHeaderView>

// Horizontal header whose first section shows a tri-state check box. A click on that section ticks the box, or
// clears it when it is ticked.
class TrackTickHeader : public QHeaderView
{
    Q_OBJECT

   public:
    explicit TrackTickHeader(QWidget* parent = nullptr);

    void setTickState(Qt::CheckState state);
    Qt::CheckState tickState() const;

   signals:
    void tickStateChanged(Qt::CheckState state);

   protected:
    void paintSection(QPainter* painter, const QRect& rect, int logicalIndex) const override;
    QSize sectionSizeFromContents(int logicalIndex) const override;

   private:
    void onSectionClicked(int logicalIndex);

    Qt::CheckState m_tick = Qt::Unchecked;
};

#endif
