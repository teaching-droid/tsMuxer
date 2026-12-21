// Copyright 2026 teaching-droid (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#include "checkboxedheaderview.h"

#include <QPainter>
#include <QStyle>
#include <QStyleOptionButton>

namespace
{
constexpr int kTickSection = 0;   // section that carries the box
constexpr int kBoxLeftInset = 4;  // gap between the section's left edge and the box area
constexpr int kTickHintWidth = 15;
}  // namespace

TrackTickHeader::TrackTickHeader(QWidget* parent) : QHeaderView(Qt::Horizontal, parent)
{
    connect(this, &QHeaderView::sectionClicked, this, &TrackTickHeader::onSectionClicked);
}

void TrackTickHeader::setTickState(Qt::CheckState state)
{
    if (state == m_tick)
        return;
    m_tick = state;
    viewport()->update();
    emit tickStateChanged(state);
}

Qt::CheckState TrackTickHeader::tickState() const { return m_tick; }

void TrackTickHeader::onSectionClicked(int logicalIndex)
{
    if (logicalIndex != kTickSection)
        return;
    setTickState(m_tick == Qt::Checked ? Qt::Unchecked : Qt::Checked);
}

void TrackTickHeader::paintSection(QPainter* painter, const QRect& rect, int logicalIndex) const
{
    painter->save();
    QHeaderView::paintSection(painter, rect, logicalIndex);
    painter->restore();

    if (logicalIndex != kTickSection || !rect.isValid())
        return;

    QStyleOptionButton box;
    box.initFrom(this);
    box.state |= QStyle::State_Raised;
    if (isEnabled())
        box.state |= QStyle::State_Enabled;
    if (window()->isActiveWindow())
        box.state |= QStyle::State_Active;
    if (m_tick == Qt::Checked)
        box.state |= QStyle::State_On;
    else if (m_tick == Qt::Unchecked)
        box.state |= QStyle::State_Off;
    else
        box.state |= QStyle::State_NoChange;
    box.text.clear();
    box.rect = rect.adjusted(kBoxLeftInset, 0, 0, 0);

    painter->save();
    style()->drawControl(QStyle::CE_CheckBox, &box, painter, this);
    painter->restore();
}

QSize TrackTickHeader::sectionSizeFromContents(int logicalIndex) const
{
    QSize size = QHeaderView::sectionSizeFromContents(logicalIndex);
    if (logicalIndex == kTickSection)
        size.setWidth(kTickHintWidth);
    return size;
}
