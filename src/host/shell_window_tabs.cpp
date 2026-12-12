#include "caption_hit_win.hpp"
#include "drag_snap.hpp"
#include "embed_container.hpp"
#include "shell_app.hpp"
#include "shell_window.hpp"
#include "tab_strip.hpp"

#include <QAction>
#include <QApplication>
#include <QCloseEvent>
#include <QCoreApplication>
#include <QCursor>
#include <QDrag>
#include <QEasingCurve>
#include <QEvent>
#include <QFontMetrics>
#include <QGraphicsOpacityEffect>
#include <QHash>
#include <QImage>
#include <QMenu>
#include <QMimeData>
#include <QMouseEvent>
#include <QPaintEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPalette>
#include <QPen>
#include <QPointer>
#include <QPropertyAnimation>
#include <QRegion>
#include <QResizeEvent>
#include <QShowEvent>
#include <QSizePolicy>
#include <QStackedWidget>
#include <QTimer>
#include <QVBoxLayout>
#include <QWindow>

#include <cmath>
#include <vector>

#ifdef Q_OS_WIN
#include <dwmapi.h>
#include <windows.h>
#elif !defined(Q_OS_MACOS)
#include <qpa/qplatformwindow.h>
#endif

#include "shell_window_paint_util.hpp"

namespace mps::host
{
	namespace
	{
		constexpr int kTabStripTop = 4;
		constexpr int kTabSlideMs = 120;
		/// Direction lock: after the insert direction is committed, the cursor
		/// must travel this far horizontally before the opposite direction is
		/// accepted. Prevents slot-boundary flip-flop from restarting every slide
		/// animation (the visible left/right shake on slow approaches).
		constexpr int kYieldSwitchMarginPx = 16;
		constexpr int kTabCornerRadius = 4;
		constexpr int kTabButtonMaxWidth = 200;
		constexpr int kTabButtonMinWidth = 72;
	} // namespace

	TabButton::TabButton(const TabInfo& info, QWidget* parent)
		: QFrame(parent)
		, m_info(info)
	{
		setObjectName(QStringLiteral("TabButton"));
		setFrameShape(QFrame::NoFrame);
		setCursor(Qt::ArrowCursor);
		setAttribute(Qt::WA_Hover, true);
		setAttribute(Qt::WA_StyledBackground, false);
		if (!m_info.isHome)
		{
			setMinimumWidth(kTabButtonMinWidth);
			setMaximumWidth(kTabButtonMaxWidth);
		}
		auto* lay = new QHBoxLayout(this);
		lay->setContentsMargins(10, 4, 6, 4);
		lay->setSpacing(6);
		m_title = new QLabel(this);
		m_title->setAttribute(Qt::WA_TransparentForMouseEvents, true);
		m_title->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
		lay->addWidget(m_title, 1);
		if (!m_info.isHome)
		{
			m_closeBtn = new QPushButton(QStringLiteral("×"), this);
			m_closeBtn->setFixedSize(18, 18);
			m_closeBtn->setFlat(true);
			m_closeBtn->setCursor(Qt::ArrowCursor);
			m_closeBtn->setFocusPolicy(Qt::NoFocus);
			// Middle-click on × should close too (button otherwise swallows the event).
			m_closeBtn->installEventFilter(this);
			lay->addWidget(m_closeBtn);
			connect(m_closeBtn, &QPushButton::clicked, this,
					[this]
					{
						emit closeRequested(m_info.tabId);
					});
		}
		refreshChrome();
		updateElidedTitle();
	}

	void TabButton::setInfo(const TabInfo& info)
	{
		m_info = info;
		updateElidedTitle();
		refreshChrome();
	}

	void TabButton::updateElidedTitle()
	{
		if (!m_title)
		{
			return;
		}
		const QString full = m_info.displayTitle();
		setToolTip(full);
		m_title->setToolTip(full);
		if (m_info.isHome)
		{
			m_title->setText(full);
			return;
		}
		const QMargins margins = layout() ? layout()->contentsMargins() : QMargins();
		const int spacing = layout() ? layout()->spacing() : 0;
		const int closeW = m_closeBtn ? (m_closeBtn->width() + spacing) : 0;
		const int avail = qMax(0, width() - margins.left() - margins.right() - closeW);
		m_title->setText(QFontMetrics(m_title->font()).elidedText(full, Qt::ElideMiddle, avail));
	}

	void TabButton::resizeEvent(QResizeEvent* event)
	{
		QFrame::resizeEvent(event);
		updateElidedTitle();
	}

	QSize TabButton::sizeHint() const
	{
		const QSize base = QFrame::sizeHint();
		if (m_info.isHome)
		{
			return base;
		}
		const QMargins margins = layout() ? layout()->contentsMargins() : QMargins(10, 4, 6, 4);
		const int spacing = layout() ? layout()->spacing() : 6;
		const int closeW = m_closeBtn ? (18 + spacing) : 0;
		const int textW = QFontMetrics(font()).horizontalAdvance(m_info.displayTitle());
		const int ideal = margins.left() + margins.right() + closeW + textW;
		return QSize(qBound(ideal, kTabButtonMinWidth, kTabButtonMaxWidth), base.height());
	}

	void TabButton::updateTitlePalette()
	{
		if (!m_title)
		{
			return;
		}
		const QPalette appPal = QApplication::palette();
		QPalette titlePal = m_title->palette();
		const QColor fg = m_active ? appPal.color(QPalette::Text) : appPal.color(QPalette::WindowText);
		titlePal.setColor(QPalette::WindowText, fg);
		titlePal.setColor(QPalette::Text, fg);
		m_title->setPalette(titlePal);
	}

	void TabButton::refreshChrome()
	{
		// Owner-drawn chrome (no QSS): keep QPushButton/QLabel on QThemeStyle when demo applies QTE.
		clearStyleSheet(this);
		clearStyleSheet(m_title);
		clearStyleSheet(m_closeBtn);
		const QPalette pal = QApplication::palette();
		setPalette(pal);
		if (m_closeBtn)
		{
			m_closeBtn->setPalette(pal);
		}
		updateTitlePalette();
		update();
	}

	void TabButton::setActive(bool on)
	{
		if (m_active == on)
		{
			return;
		}
		m_active = on;
		updateTitlePalette();
		update();
	}

	void TabButton::paintEvent(QPaintEvent* event)
	{
		Q_UNUSED(event);
		const QPalette pal = QApplication::palette();
		const QColor tabBg = pal.color(QPalette::Window);
		const QColor tabSelected = pal.color(QPalette::Base);
		const bool dark = tabBg.lightness() < 128;
		QColor idleBg = tabBg;
		if (!m_info.isHome && m_info.unhealthy)
		{
			idleBg = dark ? QColor(0x3d, 0x34, 0x20) : QColor(0xff, 0xf4, 0xe0);
		}
		const QColor fill = m_active ? tabSelected : idleBg;

		QColor accent;
		qreal penWidth = 1.0;
		if (m_info.isHome)
		{
			accent = homeTabStroke(tabBg);
			penWidth = 1.0;
		}
		else
		{
			accent =
				m_info.unhealthy ? QColor(180, 120, 20) : ((m_info.instanceIndex % 2 == 0) ? QColor(200, 60, 60) : QColor(120, 70, 180));
			penWidth = 1.5;
		}

		QPainter painter(this);
		painter.setRenderHint(QPainter::Antialiasing, true);
		const QRectF r = QRectF(rect()).adjusted(1.0, 1.0, -1.0, -1.0);
		QPainterPath path;
		path.addRoundedRect(r, kTabCornerRadius, kTabCornerRadius);
		painter.fillPath(path, fill);
		painter.setPen(QPen(accent, penWidth));
		painter.drawPath(path);
	}

	void TabButton::mousePressEvent(QMouseEvent* event)
	{
		// Middle-click closes a tab (Home is never closable).
		if (event->button() == Qt::MiddleButton)
		{
			if (!m_info.isHome)
			{
				emit closeRequested(m_info.tabId);
			}
			event->accept();
			return;
		}
		if (event->button() == Qt::RightButton)
		{
			if (!m_info.isHome && m_info.unhealthy && m_info.session)
			{
				QMenu menu(this);
				QAction* terminate = menu.addAction(tr("Terminate process"));
				if (menu.exec(event->globalPosition().toPoint()) == terminate)
				{
					emit terminateSessionRequested(m_info.session);
				}
			}
			event->accept();
			return;
		}
		if (event->button() == Qt::LeftButton)
		{
			m_dragStart = event->pos();
			m_pressActive = true;
			m_dragging = false;
			emit activated(m_info.tabId);
			event->accept();
			return;
		}
		QFrame::mousePressEvent(event);
	}

	void TabButton::mouseMoveEvent(QMouseEvent* event)
	{
		if (!m_pressActive || m_info.isHome || !(event->buttons() & Qt::LeftButton))
		{
			QFrame::mouseMoveEvent(event);
			return;
		}
		if ((event->pos() - m_dragStart).manhattanLength() < QApplication::startDragDistance())
		{
			event->accept();
			return;
		}
		if (!m_dragging)
		{
			m_dragging = true;
			emit dragStarted(m_info.tabId, m_dragStart);
		}
		event->accept();
	}

	void TabButton::mouseReleaseEvent(QMouseEvent* event)
	{
		m_pressActive = false;
		m_dragging = false;
		setCursor(Qt::ArrowCursor);
		QFrame::mouseReleaseEvent(event);
	}

	bool TabButton::eventFilter(QObject* watched, QEvent* event)
	{
		if (event->type() == QEvent::MouseButtonPress)
		{
			auto* me = static_cast<QMouseEvent*>(event);
			if (me->button() == Qt::MiddleButton && !m_info.isHome)
			{
				emit closeRequested(m_info.tabId);
				return true;
			}
		}
		return QFrame::eventFilter(watched, event);
	}

	void ShellWindow::setYieldFacePixmap(const QPixmap& pm)
	{
		m_yieldFacePm = pm;
		if (pm.isNull())
		{
			hideYieldFace();
			return;
		}
		if (m_yieldFace)
		{
			m_yieldFace->setPixmap(pm);
		}
	}

	void ShellWindow::hideYieldFace()
	{
		if (m_yieldFaceAnim)
		{
			m_yieldFaceAnim->stop();
		}
		if (m_yieldFace)
		{
			m_yieldFace->hide();
		}
	}

	void ShellWindow::positionYieldFaceAt(const QRect& globalGap, bool animate)
	{
		if (!m_titleBar)
		{
			return;
		}
		if (m_app)
		{
			const QPixmap dragFace = m_app->tabDragFacePixmap();
			if (!dragFace.isNull())
			{
				m_yieldFacePm = dragFace;
			}
		}
		if (m_yieldFacePm.isNull() || !globalGap.isValid())
		{
			hideYieldFace();
			return;
		}
		if (!m_yieldFace)
		{
			m_yieldFace = new QLabel(m_titleBar);
			m_yieldFace->setObjectName(QStringLiteral("TabYieldFace"));
			m_yieldFace->setAttribute(Qt::WA_TransparentForMouseEvents, true);
			m_yieldFace->setAttribute(Qt::WA_TranslucentBackground, true);
			m_yieldFace->setScaledContents(true);
			auto* opacity = new QGraphicsOpacityEffect(m_yieldFace);
			opacity->setOpacity(0.5);
			m_yieldFace->setGraphicsEffect(opacity);
		}
		m_yieldFace->setPixmap(m_yieldFacePm);
		const QRect local(m_titleBar->mapFromGlobal(globalGap.topLeft()), globalGap.size());
		if (!m_yieldFace->isVisible() || !animate)
		{
			if (m_yieldFaceAnim)
			{
				m_yieldFaceAnim->stop();
			}
			m_yieldFace->setGeometry(local);
		}
		else
		{
			if (!m_yieldFaceAnim)
			{
				m_yieldFaceAnim = new QPropertyAnimation(m_yieldFace, QByteArrayLiteral("geometry"), this);
				m_yieldFaceAnim->setDuration(120);
				m_yieldFaceAnim->setEasingCurve(QEasingCurve::OutCubic);
			}
			m_yieldFaceAnim->stop();
			m_yieldFaceAnim->setStartValue(m_yieldFace->geometry());
			m_yieldFaceAnim->setEndValue(local);
			m_yieldFaceAnim->start();
		}
		m_yieldFace->show();
		m_yieldFace->raise();
	}

	void ShellWindow::setTabDragHidden(qint64 tabId, bool hidden)
	{
		for (auto* btn : m_tabButtons)
		{
			if (!btn || btn->info().tabId != tabId)
			{
				continue;
			}
			// hide() rather than opacity 0: a 0-opacity widget still paints a hole
			// when re-inserted into the strip layout (flash on mouse-up tear-out).
			btn->setAttribute(Qt::WA_TransparentForMouseEvents, hidden);
			btn->setVisible(!hidden);
			break;
		}
	}

	QPixmap ShellWindow::grabTabButton(qint64 tabId) const
	{
		for (auto* btn : m_tabButtons)
		{
			if (btn && btn->info().tabId == tabId)
			{
				return btn->grab();
			}
		}
		return {};
	}

	QSize ShellWindow::tabButtonSize(qint64 tabId) const
	{
		for (auto* btn : m_tabButtons)
		{
			if (btn && btn->info().tabId == tabId)
			{
				return btn->size();
			}
		}
		return {};
	}

	void ShellWindow::updateDropInsertIndicator(int insertIndex)
	{
		if (!m_titleBar || m_tabButtons.isEmpty())
		{
			return;
		}
		insertIndex = qBound(1, insertIndex, m_tabs.size());
		if (!m_dropIndicator)
		{
			m_dropIndicator = new QWidget(m_titleBar);
			m_dropIndicator->setObjectName(QStringLiteral("DropInsertIndicator"));
			m_dropIndicator->setFixedWidth(3);
			m_dropIndicator->setAttribute(Qt::WA_TransparentForMouseEvents, true);
			QPalette tip = QApplication::palette();
			tip.setColor(QPalette::Window, tip.color(QPalette::Highlight));
			m_dropIndicator->setPalette(tip);
			m_dropIndicator->setBackgroundRole(QPalette::Window);
			m_dropIndicator->setAutoFillBackground(true);
		}

		int x = 8;
		if (insertIndex < m_tabButtons.size())
		{
			auto* btn = m_tabButtons[insertIndex];
			if (btn)
			{
				x = btn->geometry().left();
			}
		}
		else if (!m_tabButtons.isEmpty())
		{
			auto* last = m_tabButtons.last();
			if (last)
			{
				x = last->geometry().right() + 2;
			}
		}
		const int y = 4;
		const int h = qMax(8, m_titleBar->height() - 8);
		m_dropIndicator->setGeometry(x - 1, y, 3, h);
		m_dropIndicator->show();
		m_dropIndicator->raise();
	}

	void ShellWindow::clearDropInsertIndicator()
	{
		if (m_dropIndicator)
		{
			m_dropIndicator->hide();
		}
	}

	void ShellWindow::previewTabYieldAtCursor(qint64 dragTabId, QPoint globalPos, int guestWidth, int hotSpotX)
	{
		if (dragTabId == kHomeTabId || !m_tabRow || !m_titleBar)
		{
			return;
		}
		// Detached tear-out still keeps the source gap: the user can keep dragging
		// within the source strip to push sibling tabs around before release.

		QHash<qint64, TabButton*> byId;
		for (auto* b : m_tabButtons)
		{
			if (b)
			{
				byId.insert(b->info().tabId, b);
			}
		}
		const bool localDrag = byId.contains(dragTabId);
		if (!localDrag && guestWidth <= 0)
		{
			return;
		}
		if (localDrag && m_tabButtons.isEmpty())
		{
			return;
		}

		QVector<qint64> others;
		others.reserve(m_tabs.size());
		for (const auto& t : m_tabs)
		{
			if (!localDrag || t.tabId != dragTabId)
			{
				others.push_back(t.tabId);
			}
		}

		const auto widthOf = [&](qint64 id) -> int
		{
			if (id == dragTabId)
			{
				if (m_dragTabWidth > 0)
				{
					return m_dragTabWidth;
				}
				if (!localDrag && guestWidth > 0)
				{
					return guestWidth;
				}
			}
			auto* btn = byId.value(id, nullptr);
			return btn ? btn->width() : tab_strip::kTabButtonFallbackWidth;
		};

		Q_UNUSED(globalPos);
		const QPoint cur = QCursor::pos();
		const int minAmong = (!others.isEmpty() && others[0] == kHomeTabId) ? 1 : 0;
		const int dragW = qMax(1, localDrag ? widthOf(dragTabId) : guestWidth);
		const int inset = tab_strip::dragInsetForWidth(dragW);
		const int hsX = hotSpotX >= 0 ? hotSpotX : (dragW / 2);

		const int ghostLeft = cur.x() - hsX;
		const int ghostRight = ghostLeft + dragW;

		int insertAmong = others.size();
		if (m_yieldDragTabId == dragTabId && !m_yieldOrder.isEmpty())
		{
			const int idx = m_yieldOrder.indexOf(dragTabId);
			if (idx >= 0)
			{
				insertAmong = idx;
			}
		}
		else if (localDrag)
		{
			for (int i = 0; i < m_tabs.size(); ++i)
			{
				if (m_tabs[i].tabId == dragTabId)
				{
					insertAmong = i;
					break;
				}
			}
		}

		int originX = m_stripDragOriginX;
		if (originX <= 0)
		{
			for (auto* b : m_tabButtons)
			{
				if (b)
				{
					originX = b->geometry().left();
					break;
				}
			}
		}
		if (originX <= 0)
		{
			originX = tab_strip::kTabStripMargin;
		}

		std::vector<int> otherWidths;
		otherWidths.reserve(static_cast<size_t>(others.size()));
		for (qint64 id : others)
		{
			otherWidths.push_back(widthOf(id));
		}

		// Map pure local centers (origin 0) into title-bar global X.
		const int originGlobalX = m_titleBar->mapToGlobal(QPoint(originX, 0)).x();
		const int localGhostLeft = ghostLeft - originGlobalX;
		const int localGhostRight = ghostRight - originGlobalX;

		insertAmong = tab_strip::computeYieldInsertAmong(otherWidths, dragW, localGhostLeft, localGhostRight, inset, minAmong, insertAmong);

		std::vector<int64_t> othersStd;
		othersStd.reserve(static_cast<size_t>(others.size()));
		for (qint64 id : others)
		{
			othersStd.push_back(id);
		}
		const auto idsStd = tab_strip::buildYieldOrder(othersStd, insertAmong, dragTabId);
		QVector<qint64> ids;
		ids.reserve(static_cast<int>(idsStd.size()));
		for (int64_t id : idsStd)
		{
			ids.push_back(id);
		}

		if (m_yieldDragTabId == dragTabId && m_yieldOrder == ids && m_stripDragLayoutActive)
		{
			// Order unchanged: siblings and the parked preview face stay put.
			return;
		}
		// Direction lock: once this drag has an applied insert slot, changing it
		// requires a deliberate horizontal move away from the commit point. A
		// 1–2 px straddle at the boundary keeps the current slot.
		const bool hasApplied = m_yieldDragTabId == dragTabId && !m_yieldOrder.isEmpty();
		const int appliedAmong = hasApplied ? static_cast<int>(m_yieldOrder.indexOf(dragTabId)) : -1;
		if (hasApplied && appliedAmong >= 0 && insertAmong != appliedAmong && m_hasYieldCommitX
			&& qAbs(cur.x() - m_yieldCommitX) < kYieldSwitchMarginPx)
		{
			return;
		}
		m_yieldCommitX = cur.x();
		m_hasYieldCommitX = true;
		m_yieldDragTabId = dragTabId;
		m_yieldOrder = ids;

		ensureStripDragLayout(localDrag ? dragTabId : 0, localDrag ? 0 : dragW);
		clearDropInsertIndicator();

		int x = m_stripDragOriginX > 0 ? m_stripDragOriginX : tab_strip::kTabStripMargin;
		const int y = tabStripContentY();
		QRect gapGlobal;
		const int gapH = m_tabButtons.isEmpty() ? tab_strip::kTabButtonHeight : m_tabButtons.first()->height();
		for (qint64 id : ids)
		{
			if (id == dragTabId)
			{
				gapGlobal = QRect(m_titleBar->mapToGlobal(QPoint(x, y)), QSize(dragW, gapH));
				x += dragW + tab_strip::kTabSpacing;
				continue;
			}
			auto* btn = byId.value(id, nullptr);
			if (!btn)
			{
				continue;
			}
			const int w = widthOf(id);
			const int h = btn->height();
			const QRect geo(x, y, w, h);
			animateTabGeometry(btn, geo);
			x += w + tab_strip::kTabSpacing;
		}
		positionYieldFaceAt(gapGlobal, /*animate=*/true);
	}

	int ShellWindow::yieldInsertIndex() const
	{
		if (m_yieldDragTabId == 0 || m_yieldOrder.isEmpty())
		{
			return -1;
		}
		return m_yieldOrder.indexOf(m_yieldDragTabId);
	}

	QRect ShellWindow::tabDragSlotGlobalRect(qint64 tabId) const
	{
		if (!m_titleBar)
		{
			return {};
		}
		const auto widthOf = [this](qint64 id) -> int
		{
			if (id == m_yieldDragTabId && m_dragTabWidth > 0)
			{
				return m_dragTabWidth;
			}
			for (auto* b : m_tabButtons)
			{
				if (b && b->info().tabId == id)
				{
					return b->width();
				}
			}
			return m_dragTabWidth > 0 ? m_dragTabWidth : tab_strip::kTabButtonFallbackWidth;
		};

		if (m_yieldDragTabId == tabId && !m_yieldOrder.isEmpty())
		{
			int x = m_stripDragOriginX > 0 ? m_stripDragOriginX : tab_strip::kTabStripMargin;
			const int y = tabStripContentY();
			int h = tab_strip::kTabButtonHeight;
			for (auto* b : m_tabButtons)
			{
				if (b)
				{
					h = b->height();
					break;
				}
			}
			for (qint64 id : m_yieldOrder)
			{
				const int w = widthOf(id);
				if (id == tabId)
				{
					return QRect(m_titleBar->mapToGlobal(QPoint(x, y)), QSize(w, h));
				}
				x += w + tab_strip::kTabSpacing;
			}
		}

		for (auto* btn : m_tabButtons)
		{
			if (btn && btn->info().tabId == tabId)
			{
				return QRect(btn->mapToGlobal(QPoint(0, 0)), btn->size());
			}
		}
		return {};
	}

	bool ShellWindow::commitTabYieldPreview()
	{
		if (m_yieldDragTabId == 0 || m_yieldOrder.isEmpty())
		{
			return false;
		}
		// Merge guest preview — tab is not in this shell's model.
		if (!findTab(m_yieldDragTabId))
		{
			return false;
		}
		QHash<qint64, TabInfo> byId;
		for (const auto& t : m_tabs)
		{
			byId.insert(t.tabId, t);
		}
		QVector<TabInfo> next;
		next.reserve(m_yieldOrder.size());
		for (qint64 id : m_yieldOrder)
		{
			auto it = byId.find(id);
			if (it != byId.end())
			{
				next.push_back(it.value());
				byId.erase(it);
			}
		}
		for (auto it = byId.begin(); it != byId.end(); ++it)
		{
			next.push_back(it.value());
		}
		const qint64 dragId = m_yieldDragTabId;
		// Keep the drag tab hidden across strip restore so layout reflow cannot
		// flash a second face before rebuildTabs replaces the buttons.
		clearTabYieldPreview(/*keepDragTabHidden=*/true);
		m_tabs = next;
		rebuildTabs();
		setActiveTab(dragId);
		return true;
	}

	void ShellWindow::ensureStripDragLayout(qint64 hideTabId, int guestWidth)
	{
		if (m_stripDragLayoutActive || !m_tabRow || !m_titleBar)
		{
			if (guestWidth > 0)
			{
				m_dragTabWidth = guestWidth;
			}
			return;
		}
		m_stripDragLayoutActive = true;
		QHash<qint64, QRect> geos;
		m_stripDragOriginX = tab_strip::kTabStripMargin;
		bool originSet = false;
		if (guestWidth > 0)
		{
			m_dragTabWidth = guestWidth;
		}
		for (auto* btn : m_tabButtons)
		{
			if (!btn)
			{
				continue;
			}
			geos.insert(btn->info().tabId, btn->geometry());
			if (!originSet)
			{
				m_stripDragOriginX = btn->geometry().left();
				originSet = true;
			}
			if (hideTabId != 0 && btn->info().tabId == hideTabId && m_dragTabWidth <= 0)
			{
				m_dragTabWidth = btn->width();
			}
		}
		while (QLayoutItem* item = m_tabRow->takeAt(0))
		{
			delete item;
		}
		for (auto* btn : m_tabButtons)
		{
			if (!btn)
			{
				continue;
			}
			btn->setParent(m_titleBar);
			btn->setGeometry(geos.value(btn->info().tabId));
			if (hideTabId != 0 && btn->info().tabId == hideTabId)
			{
				btn->hide();
			}
			else
			{
				btn->show();
				btn->raise();
			}
		}
		if (hideTabId != 0)
		{
			setTabDragHidden(hideTabId, true);
		}
		// Catch drops in the open gap (no tab widget there during yield/merge).
		m_titleBar->setAcceptDrops(true);
		if (m_stripDropFilter)
		{
			m_titleBar->installEventFilter(m_stripDropFilter);
		}
		scheduleCaptionHitCacheRefresh(); // strip relayout shifts tab rects / buttons
	}

	void ShellWindow::animateTabGeometry(TabButton* btn, const QRect& target)
	{
		if (!btn)
		{
			return;
		}
		if (btn->geometry() == target)
		{
			return;
		}
		QPropertyAnimation*& anim = m_tabSlideAnims[btn->info().tabId];
		if (!anim)
		{
			anim = new QPropertyAnimation(btn, "geometry", this);
			anim->setDuration(kTabSlideMs);
			anim->setEasingCurve(QEasingCurve::OutCubic);
			// Settled geometry feeds the NC hit-test rect cache.
			connect(anim, &QPropertyAnimation::finished, this,
					[this]()
					{
						scheduleCaptionHitCacheRefresh();
					});
		}
		anim->stop();
		anim->setStartValue(btn->geometry());
		anim->setEndValue(target);
		anim->start();
	}

	void ShellWindow::stopTabSlideAnimations()
	{
		for (auto it = m_tabSlideAnims.begin(); it != m_tabSlideAnims.end(); ++it)
		{
			if (it.value())
			{
				it.value()->stop();
				it.value()->deleteLater();
			}
		}
		m_tabSlideAnims.clear();
	}

	void ShellWindow::beginTabStripUpdate()
	{
		if (m_tabStripUpdateDepth++ == 0 && m_titleBar)
		{
			m_titleBar->setUpdatesEnabled(false);
		}
	}

	void ShellWindow::endTabStripUpdate()
	{
		if (m_tabStripUpdateDepth <= 0)
		{
			return;
		}
		if (--m_tabStripUpdateDepth == 0 && m_titleBar)
		{
			m_titleBar->setUpdatesEnabled(true);
			m_titleBar->update();
		}
	}

	void ShellWindow::clearTabYieldPreview(bool keepDragTabHidden)
	{
		stopTabSlideAnimations();
		const qint64 wasDragTab = m_yieldDragTabId;
		const bool had = (m_yieldDragTabId != 0) || !m_yieldOrder.isEmpty() || m_stripDragLayoutActive;
		// Multi-tab tear-out: OLE sink / other-shell DragMove often clears yield with
		// keep=false. That must not resurrect the source drag tab while DoDragDrop
		// is still running (mid-drag strip residue). Cancel paths unhide explicitly
		// after m_dragActive is cleared, or via setTabDragHidden in endTabDrag.
		qint64 forceKeepHiddenId = 0;
		if (m_app && m_app->isTabDragActive() && m_app->dragSourceWindow() == this && !m_app->isDragMoveWholeShell())
		{
			forceKeepHiddenId = m_app->dragTabId();
			if (forceKeepHiddenId != 0)
			{
				keepDragTabHidden = true;
			}
		}
		m_yieldDragTabId = 0;
		m_yieldOrder.clear();
		m_stripDragLayoutActive = false;
		m_yieldCommitX = 0;
		m_hasYieldCommitX = false;
		m_dragTabWidth = 0;
		m_stripDragOriginX = 0;
		if (m_titleBar)
		{
			m_titleBar->setAcceptDrops(false);
		}
		if (wasDragTab != 0 && !keepDragTabHidden)
		{
			setTabDragHidden(wasDragTab, false);
		}
		if (m_yieldFace)
		{
			hideYieldFace();
		}
		if (forceKeepHiddenId != 0)
		{
			setTabDragHidden(forceKeepHiddenId, true);
		}
		if (!had || !m_tabRow)
		{
			return;
		}
		beginTabStripUpdate();
		while (QLayoutItem* item = m_tabRow->takeAt(0))
		{
			delete item;
		}
		for (auto* b : m_tabButtons)
		{
			if (b)
			{
				m_tabRow->addWidget(b);
			}
		}
		endTabStripUpdate();
		scheduleCaptionHitCacheRefresh(); // restored strip relayout shifts tab rects
	}

	QRect ShellWindow::tabStripGlobalRect() const
	{
		// During yield, include the reserved drag gap (not only live button rects).
		if (m_stripDragLayoutActive && m_titleBar && !m_yieldOrder.isEmpty())
		{
			const auto widthOf = [this](qint64 id) -> int
			{
				if (id == m_yieldDragTabId && m_dragTabWidth > 0)
				{
					return m_dragTabWidth;
				}
				for (auto* b : m_tabButtons)
				{
					if (b && b->info().tabId == id)
					{
						return b->width();
					}
				}
				return m_dragTabWidth > 0 ? m_dragTabWidth : tab_strip::kTabButtonFallbackWidth;
			};
			int x = m_stripDragOriginX > 0 ? m_stripDragOriginX : tab_strip::kTabStripMargin;
			int h = tab_strip::kTabButtonHeight;
			for (auto* b : m_tabButtons)
			{
				if (b)
				{
					h = b->height();
					break;
				}
			}
			int total = 0;
			for (int i = 0; i < m_yieldOrder.size(); ++i)
			{
				total += widthOf(m_yieldOrder[i]);
				if (i + 1 < m_yieldOrder.size())
				{
					total += tab_strip::kTabSpacing;
				}
			}
			QRect band(m_titleBar->mapToGlobal(QPoint(x, tabStripContentY())), QSize(qMax(total, 1), h));
			if (m_tabDropTrail)
			{
				const QRect r(m_tabDropTrail->mapToGlobal(QPoint(0, 0)), m_tabDropTrail->size());
				band = band.united(r);
			}
			return band;
		}

		QRect band;
		bool any = false;
		for (auto* btn : m_tabButtons)
		{
			if (!btn)
			{
				continue;
			}
			const QRect r(btn->mapToGlobal(QPoint(0, 0)), btn->size());
			band = any ? band.united(r) : r;
			any = true;
		}
		if (m_tabDropTrail)
		{
			const QRect r(m_tabDropTrail->mapToGlobal(QPoint(0, 0)), m_tabDropTrail->size());
			band = any ? band.united(r) : r;
			any = true;
		}
		if (!any && m_titleBar)
		{
			band = QRect(m_titleBar->mapToGlobal(QPoint(0, 0)), m_titleBar->size());
		}
		return band;
	}

	int ShellWindow::tabStripContentY() const
	{
		// Resting HBoxLayout vertically centers Preferred-height tabs inside the
		// title-bar margins — do not assume y == kTabStripTop (that looks too high).
		for (auto* btn : m_tabButtons)
		{
			if (!btn || !btn->isVisibleTo(m_titleBar))
			{
				continue; // skip the hidden dragged tab
			}
			return btn->y();
		}
		if (m_titleBar)
		{
			const int avail = qMax(1, m_titleBar->height() - 8);
			const int tabH = m_tabButtons.isEmpty() || !m_tabButtons.first() ? tab_strip::kTabButtonHeight : m_tabButtons.first()->height();
			return 4 + qMax(0, (avail - tabH) / 2);
		}
		return kTabStripTop;
	}

	int ShellWindow::tabRowTopGlobal() const
	{
		// Live sibling Y is stable in Y (yield only animates X) and matches resting
		// vertical centering — avoids the ghost sitting a few px above the row.
		for (auto* btn : m_tabButtons)
		{
			if (!btn || !btn->isVisibleTo(m_titleBar))
			{
				continue;
			}
			return btn->mapToGlobal(QPoint(0, 0)).y();
		}
		if (m_titleBar)
		{
			return m_titleBar->mapToGlobal(QPoint(0, tabStripContentY())).y();
		}
		return QCursor::pos().y();
	}

	TabButton* ShellWindow::makeTabButton(const TabInfo& info)
	{
		auto* btn = new TabButton(info, m_titleBar);
		btn->setActive(info.tabId == m_activeTabId);
		connect(btn, &TabButton::activated, this, &ShellWindow::tabActivated);
		connect(btn, &TabButton::closeRequested, this, &ShellWindow::tabCloseRequested);
		connect(btn, &TabButton::terminateSessionRequested, this, &ShellWindow::terminateSessionRequested);
		if (!info.isHome)
		{
			connect(btn, &TabButton::dragStarted, this, &ShellWindow::runTabDrag);
		}
		if (m_stripDropFilter)
		{
			btn->setAcceptDrops(true);
			btn->installEventFilter(m_stripDropFilter);
		}
		return btn;
	}

	void ShellWindow::removeTabButton(qint64 tabId)
	{
		for (int i = 0; i < m_tabButtons.size(); ++i)
		{
			TabButton* btn = m_tabButtons[i];
			if (!btn || btn->info().tabId != tabId)
			{
				continue;
			}
			m_tabButtons.removeAt(i);
			if (m_tabRow)
			{
				m_tabRow->removeWidget(btn);
			}
			btn->setParent(nullptr);
			btn->deleteLater();
			return;
		}
	}

	void ShellWindow::rebuildTabs()
	{
		while (QLayoutItem* item = m_tabRow->takeAt(0))
		{
			if (auto* w = item->widget())
			{
				w->deleteLater();
			}
			delete item;
		}
		m_tabButtons.clear();
		for (const auto& t : m_tabs)
		{
			auto* btn = makeTabButton(t);
			m_tabButtons.push_back(btn);
			m_tabRow->addWidget(btn);
		}
		reinstallStripDropTargets();
		scheduleCaptionHitCacheRefresh(); // tab set changed: refresh tab + button rects
	}
} // namespace mps::host
