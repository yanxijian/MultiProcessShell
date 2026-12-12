#include "shell_window.hpp"

#include "caption_hit_win.hpp"
#include "drag_snap.hpp"
#include "embed_container.hpp"
#include "shell_app.hpp"
#include "shell_window_chrome.hpp"
#include "shell_window_paint_util.hpp"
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

namespace mps::host
{
	namespace
	{
		qint64 g_nextShellId = 1;

		constexpr int kTitleBarHeight = 40;
		constexpr int kCaptionButtonW = 28;
		constexpr int kCaptionButtonH = 24;

		/// Plain arrow for QDrag::setDragCursor. QCursor(Arrow).pixmap() is often null
		/// on Windows, which leaves the native OLE "Move" badge (small right arrow).
		[[nodiscard]] QPixmap plainArrowDragCursorPixmap()
		{
			const qreal dpr = qApp ? qApp->devicePixelRatio() : 1.0;
			const int dim = int(std::ceil(32 * dpr));
			QPixmap pm(dim, dim);
			pm.fill(Qt::transparent);
			pm.setDevicePixelRatio(dpr);
			QPainter p(&pm);
			p.setRenderHint(QPainter::Antialiasing, true);
			QPainterPath path;
			path.moveTo(1.0, 1.0);
			path.lineTo(1.0, 21.0);
			path.lineTo(5.5, 16.5);
			path.lineTo(9.5, 26.0);
			path.lineTo(12.5, 24.5);
			path.lineTo(8.0, 15.0);
			path.lineTo(15.0, 15.0);
			path.closeSubpath();
			p.setPen(QPen(QColor(0, 0, 0), 1.15));
			p.setBrush(QColor(255, 255, 255));
			p.drawPath(path);
			return pm;
		}

#ifdef Q_OS_WIN

#endif
	} // namespace

	ShellWindow::ShellWindow(ShellApp* app, QWidget* parent)
		: QMainWindow(parent)
		, m_app(app)
		, m_shellId(g_nextShellId++)
	{
		setWindowFlags(Qt::Window | Qt::FramelessWindowHint);
		// Windows: opaque top-level only. Layered/translucent + SetParent embed = blank/hang.
		// macOS: content-view cornerRadius needs a non-opaque NSWindow so the
		// compositor can AA the arc against the desktop.
#ifdef Q_OS_MACOS
		setAttribute(Qt::WA_TranslucentBackground, true);
#else
		setAttribute(Qt::WA_TranslucentBackground, false);
#endif
		setAutoFillBackground(true);
		setBackgroundRole(QPalette::Window);
		clearMask();
		setMinimumSize(720, 480);
		resize(960, 640);
		setWindowTitle(QStringLiteral("Shell"));

#ifdef Q_OS_WIN
		// Windows Aero snap (drag caption to the screen top → maximize, edge
		// halves, Win+arrows) is silently disabled for frameless windows:
		// Qt's FramelessWindowHint creates a plain WS_POPUP
		// (qwindowswindow.cpp WindowCreationData), and the system snap engine
		// requires BOTH WS_MAXIMIZEBOX and WS_THICKFRAME (verified by probe:
		// either style alone → no snap). Restore both — WM_NCCALCSIZE below
		// removes the resize border THICKFRAME would otherwise inset, and NC
		// hit-testing already routes caption/buttons/edges ourselves.
		if (HWND hwnd = reinterpret_cast<HWND>(winId()))
		{
			const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
			SetWindowLongPtrW(hwnd, GWL_STYLE, style | WS_MAXIMIZEBOX | WS_THICKFRAME);
			applyWin32ShellFrame(hwnd, QApplication::palette().color(QPalette::Window).lightness() < 128);
		}
#endif

		auto* root = new ChromeRoot(this);
		m_root = root;
		setCentralWidget(m_root);
		m_rootLay = new QVBoxLayout(m_root);
		m_rootLay->setContentsMargins(0, 0, 0, 0);
		m_rootLay->setSpacing(0);

		m_titleBar = new QWidget(m_root);
		m_titleBar->setObjectName(QStringLiteral("TitleBar"));
		m_titleBar->setFixedHeight(kTitleBarHeight);
		auto* titleLay = new QHBoxLayout(m_titleBar);
		titleLay->setContentsMargins(8, 4, 8, 4);
		titleLay->setSpacing(6);

		m_tabRow = new QHBoxLayout();
		m_tabRow->setSpacing(6);
		m_tabRow->setContentsMargins(0, 0, 0, 0);
		titleLay->addLayout(m_tabRow, 0);

		// Blank trail after tabs: drop-to-append zone (not window buttons).
		// Window dragging now comes from the NC hit test (caption_hit_win.cpp),
		// not from a mouse filter on this widget.
		m_tabDropTrail = new QWidget(m_titleBar);
		m_tabDropTrail->setObjectName(QStringLiteral("TabDropTrail"));
		m_tabDropTrail->setMinimumWidth(48);
		m_tabDropTrail->setCursor(Qt::ArrowCursor);
		titleLay->addWidget(m_tabDropTrail, 1);

		auto* minBtn = new QPushButton(QStringLiteral("—"), m_titleBar);
		auto* maxBtn = new QPushButton(QStringLiteral("□"), m_titleBar);
		auto* closeBtn = new QPushButton(QStringLiteral("×"), m_titleBar);
		m_minBtn = minBtn;
		m_maxBtn = maxBtn;
		m_closeBtn = closeBtn;
		for (auto* b : {minBtn, maxBtn, closeBtn})
		{
			b->setFixedSize(kCaptionButtonW, kCaptionButtonH);
			b->setFlat(true);
			b->setFocusPolicy(Qt::NoFocus);
			titleLay->addWidget(b);
		}
		// Window buttons act through WM_NCLBUTTONUP (caption_hit_win.cpp):
		// they report HTMINBUTTON/HTMAXBUTTON/HTCLOSE, so client-side clicked()
		// never fires — no connections are made here.
		// Fallback refresh trigger for the NC caption rect cache.
		m_titleBar->installEventFilter(this);

		auto* titleSep = new QFrame(m_root);
		titleSep->setObjectName(QStringLiteral("TitleBarSep"));
		titleSep->setFrameShape(QFrame::NoFrame);
		titleSep->setFixedHeight(1);
		m_titleBarSep = titleSep;

		m_stack = new QStackedWidget(m_root);
		m_homeSlot = new QWidget(m_stack);
		auto* homeLay = new QVBoxLayout(m_homeSlot);
		homeLay->setContentsMargins(0, 0, 0, 0);
		homeLay->setSpacing(0);
		m_embed = new EmbedContainer(m_stack);
		m_faultPage = new QWidget(m_stack);
		m_faultPage->setObjectName(QStringLiteral("SessionFaultPage"));
		auto* faultLay = new QVBoxLayout(m_faultPage);
		faultLay->setContentsMargins(32, 32, 32, 32);
		faultLay->setSpacing(12);
		faultLay->addStretch(1);
		m_faultTitle = new QLabel(tr("This tab is not responding"), m_faultPage);
		{
			QFont titleFont = m_faultTitle->font();
			titleFont.setPointSizeF(titleFont.pointSizeF() + 4.0);
			titleFont.setBold(true);
			m_faultTitle->setFont(titleFont);
		}
		m_faultTitle->setAlignment(Qt::AlignHCenter);
		m_faultDetail = new QLabel(m_faultPage);
		m_faultDetail->setWordWrap(true);
		m_faultDetail->setAlignment(Qt::AlignHCenter);
		auto* faultBtns = new QHBoxLayout();
		faultBtns->addStretch(1);
		m_faultCloseBtn = new QPushButton(tr("Close tab"), m_faultPage);
		m_faultTerminateBtn = new QPushButton(tr("Terminate process"), m_faultPage);
		faultBtns->addWidget(m_faultCloseBtn);
		faultBtns->addWidget(m_faultTerminateBtn);
		faultBtns->addStretch(1);
		faultLay->addWidget(m_faultTitle);
		faultLay->addWidget(m_faultDetail);
		faultLay->addSpacing(8);
		faultLay->addLayout(faultBtns);
		faultLay->addStretch(2);
		connect(m_faultCloseBtn, &QPushButton::clicked, this,
				[this]()
				{
					emit tabCloseRequested(m_activeTabId);
				});
		connect(m_faultTerminateBtn, &QPushButton::clicked, this,
				[this]()
				{
					if (const TabInfo* t = findTab(m_activeTabId); t && t->session)
					{
						emit terminateSessionRequested(t->session);
					}
				});
		m_stack->addWidget(m_homeSlot);
		m_stack->addWidget(m_embed);
		m_stack->addWidget(m_faultPage);
		connect(m_embed, &EmbedContainer::embedHostChanged, this, &ShellWindow::scheduleRenderHeal);

		m_rootLay->addWidget(m_titleBar);
		m_rootLay->addWidget(titleSep);
		m_rootLay->addWidget(m_stack, 1);

		m_tabs.push_back(TabInfo::makeHome());
		m_activeTabId = kHomeTabId;
		m_activationHistory = {kHomeTabId};
		rebuildTabs();
		syncWorkspace();
		applyThemeChrome();
		setAcceptDrops(true);
		scheduleCaptionHitCacheRefresh(); // initial NC hit-test rect cache
	}

	void ShellWindow::setHomeContent(QWidget* content)
	{
		if (!m_homeSlot)
		{
			return;
		}
		QLayout* lay = m_homeSlot->layout();
		if (!lay)
		{
			lay = new QVBoxLayout(m_homeSlot);
			lay->setContentsMargins(0, 0, 0, 0);
			lay->setSpacing(0);
		}
		while (QLayoutItem* item = lay->takeAt(0))
		{
			if (QWidget* w = item->widget())
			{
				w->deleteLater();
			}
			delete item;
		}
		if (content)
		{
			lay->addWidget(content);
		}
		applyThemeChrome();
		syncWorkspace();
	}

	void ShellWindow::applyThemeChrome()
	{
		// Host chrome must not use QSS when Demo installs QThemeStyle: stylesheets
		// steal painting from QTE for QPushButton and leave sticky Light colors.
		const QPalette pal = QApplication::palette();
		setPalette(pal);
		clearStyleSheet(this);
		applyPaletteFill(m_titleBar, pal, QPalette::Window);
		if (m_titleBarSep)
		{
			clearStyleSheet(m_titleBarSep);
			const QColor sep = softDividerStroke(pal.color(QPalette::Window));
			QPalette sepPal = pal;
			sepPal.setColor(QPalette::Window, sep);
			m_titleBarSep->setPalette(sepPal);
			m_titleBarSep->setBackgroundRole(QPalette::Window);
			m_titleBarSep->setAutoFillBackground(true);
		}
		if (m_tabDropTrail)
		{
			// Must stay opaque: transparent trail passes clicks through on some platforms.
			applyPaletteFill(m_tabDropTrail, pal, QPalette::Window);
			m_tabDropTrail->setCursor(Qt::ArrowCursor);
		}
		if (m_root)
		{
			applyPaletteFill(m_root, pal, QPalette::Window);
			m_root->setAttribute(Qt::WA_TranslucentBackground, false);
		}
		applyPaletteFill(m_homeSlot, pal, QPalette::Window);
		applyPaletteFill(m_stack, pal, QPalette::Window);
		for (auto* b : {m_minBtn, m_maxBtn, m_closeBtn})
		{
			if (b)
			{
				clearStyleSheet(b);
				b->setPalette(pal);
			}
		}
		if (m_dropIndicator)
		{
			clearStyleSheet(m_dropIndicator);
			QPalette tip = pal;
			tip.setColor(QPalette::Window, pal.color(QPalette::Highlight));
			m_dropIndicator->setPalette(tip);
			m_dropIndicator->setBackgroundRole(QPalette::Window);
			m_dropIndicator->setAutoFillBackground(true);
		}
		for (TabButton* btn : m_tabButtons)
		{
			if (btn)
			{
				btn->refreshChrome();
			}
		}
		updateFrameChrome();
		update();
	}

	void ShellWindow::scheduleEmbedResync()
	{
		if (m_embedResyncPending)
		{
			return;
		}
		m_embedResyncPending = true;
		QTimer::singleShot(0, this,
						   [this]
						   {
							   m_embedResyncPending = false;
							   if (m_embed && m_embed->isVisible() && m_embed->has(m_activeTabId))
							   {
								   m_embed->resyncActive();
							   }
						   });
	}

	void ShellWindow::showEvent(QShowEvent* event)
	{
		QMainWindow::showEvent(event);
		updateFrameChrome();
	}

	void ShellWindow::changeEvent(QEvent* event)
	{
		QMainWindow::changeEvent(event);
		if (event && event->type() == QEvent::WindowStateChange)
		{
			updateFrameChrome();
			scheduleEmbedResync();
			// Maximize/restore transitions churn the DWM frame and the window
			// region; heal the render surface once the state has settled.
			scheduleRenderHeal();
		}
	}

	void ShellWindow::resizeEvent(QResizeEvent* event)
	{
		QMainWindow::resizeEvent(event);
		updateFrameChrome();
		// Geometry sync is EmbedContainer::resizeEvent — avoid SetParent storms here.
	}

	void ShellWindow::syncWorkspace()
	{
		if (!m_stack)
		{
			return;
		}
		const TabInfo* active = findTab(m_activeTabId);
		if (!active || active->isHome)
		{
			if (m_embed)
			{
				m_embed->clearActive(true);
				m_embed->hide();
			}
			if (m_faultPage)
			{
				m_faultPage->hide();
			}
			m_stack->setCurrentWidget(m_homeSlot);
			m_homeSlot->show();
			m_homeSlot->raise();
			return;
		}
		if (active->needsFaultPage())
		{
			if (m_embed)
			{
				m_embed->clearActive(true);
				m_embed->hide();
			}
			if (m_homeSlot)
			{
				m_homeSlot->hide();
			}
			updateFaultPage();
			m_stack->setCurrentWidget(m_faultPage);
			m_faultPage->show();
			m_faultPage->raise();
			return;
		}
		if (!m_embed || !m_embed->has(m_activeTabId))
		{
			m_embed->clearActive(true);
			m_embed->hide();
			if (m_faultPage)
			{
				m_faultPage->hide();
			}
			m_stack->setCurrentWidget(m_homeSlot);
			m_homeSlot->show();
			m_homeSlot->raise();
			return;
		}
		if (m_faultPage)
		{
			m_faultPage->hide();
		}
		if (m_homeSlot)
		{
			m_homeSlot->hide();
		}
		m_stack->setCurrentWidget(m_embed);
		m_embed->show();
		m_embed->activate(m_activeTabId);
		scheduleEmbedResync();
		scheduleRenderHeal();
	}

	void ShellWindow::updateFaultPage()
	{
		const TabInfo* active = findTab(m_activeTabId);
		if (!m_faultPage || !active)
		{
			return;
		}
		if (active->crashed)
		{
			m_faultTitle->setText(tr("This tab has crashed"));
			m_faultDetail->setText(tr("The client process has exited. You can close this tab or reopen the document."));
			m_faultTerminateBtn->setVisible(false);
		}
		else
		{
			m_faultTitle->setText(tr("This tab is not responding"));
			m_faultDetail->setText(tr(
				"The client has not sent a heartbeat for a while. You can terminate the process and close the tab, or try again later."));
			m_faultTerminateBtn->setVisible(active->session != nullptr);
		}
	}

	void ShellWindow::releaseEmbedTrackingForTab(qint64 tabId)
	{
		if (!m_embed)
		{
			return;
		}
		m_embed->releaseActiveIfTab(tabId);
	}

	int ShellWindow::clientTabCount() const
	{
		int n = 0;
		for (const auto& t : m_tabs)
		{
			if (!t.isHome)
			{
				++n;
			}
		}
		return n;
	}

	bool ShellWindow::isOverTabDropZone(QPoint globalPos) const
	{
		if (!m_titleBar)
		{
			return false;
		}
		// Full strip band (buttons + gaps + trail), not only individual tab widgets.
		const QRect band = tabStripGlobalRect();
		if (band.isValid() && band.adjusted(0, -6, 0, 10).contains(globalPos))
		{
			return true;
		}
		if (m_tabDropTrail)
		{
			const QRect r(m_tabDropTrail->mapToGlobal(QPoint(0, 0)), m_tabDropTrail->size());
			if (r.adjusted(0, -6, 0, 10).contains(globalPos))
			{
				return true;
			}
		}
		return false;
	}

	bool ShellWindow::isNearTabDropZone(QPoint globalPos, int verticalSlop, int horizontalSlop) const
	{
		if (!m_titleBar)
		{
			return false;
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
		if (!any)
		{
			const QRect r(m_titleBar->mapToGlobal(QPoint(0, 0)), m_titleBar->size());
			band = r;
		}
		return band.adjusted(-horizontalSlop, -verticalSlop, horizontalSlop, verticalSlop).contains(globalPos);
	}

	bool ShellWindow::isStripDropTarget(const QObject* watched) const
	{
		if (!watched || !m_titleBar)
		{
			return false;
		}
		if (watched == m_tabDropTrail)
		{
			return true;
		}
		// While yielding, titleBar catches drops in the open gap under the ghost.
		if (m_stripDragLayoutActive && watched == m_titleBar)
		{
			return true;
		}
		const auto* w = qobject_cast<const QWidget*>(watched);
		if (!w)
		{
			return false;
		}
		// Tab buttons only — not window min/max/close, not the whole title bar.
		for (auto* btn : m_tabButtons)
		{
			if (btn == w || (btn && btn->isAncestorOf(w)))
			{
				return true;
			}
		}
		return false;
	}

	void ShellWindow::installStripDropFilter(QObject* filter)
	{
		m_stripDropFilter = filter;
		setAcceptDrops(false);
		if (m_titleBar)
		{
			m_titleBar->setAcceptDrops(false);
		}
		reinstallStripDropTargets();
	}

	void ShellWindow::reinstallStripDropTargets()
	{
		if (!m_stripDropFilter || !m_titleBar)
		{
			return;
		}
		// Narrow hot zone: tabs + trailing strip only.
		if (m_tabDropTrail)
		{
			m_tabDropTrail->setAcceptDrops(true);
			m_tabDropTrail->installEventFilter(m_stripDropFilter);
		}
		for (auto* btn : m_tabButtons)
		{
			if (!btn)
			{
				continue;
			}
			btn->setAcceptDrops(true);
			btn->installEventFilter(m_stripDropFilter);
		}
	}

	void ShellWindow::addTab(const TabInfo& info)
	{
		insertTab(info, m_tabs.size());
	}

	void ShellWindow::setTabTitle(qint64 tabId, const QString& title)
	{
		if (tabId == kHomeTabId || title.isEmpty())
		{
			return;
		}
		if (TabInfo* t = findTab(tabId))
		{
			t->title = title;
		}
		for (TabButton* btn : m_tabButtons)
		{
			if (btn && btn->info().tabId == tabId)
			{
				TabInfo info = btn->info();
				info.title = title;
				btn->setInfo(info);
				break;
			}
		}
	}

	void ShellWindow::insertTab(const TabInfo& info, int insertIndex)
	{
		if (info.isHome)
		{
			return;
		}
		// Home stays at index 0; client tabs occupy [1, size].
		insertIndex = tab_strip::clampClientInsertIndex(insertIndex, m_tabs.size());
		m_tabs.insert(insertIndex, info);
		if (m_tabRow)
		{
			auto* btn = makeTabButton(info);
			m_tabButtons.insert(insertIndex, btn);
			if (m_stripDragLayoutActive)
			{
				btn->setParent(m_titleBar);
				const int tabW = m_dragTabWidth > 0 ? m_dragTabWidth : qMax(btn->width(), tab_strip::kTabButtonFallbackWidth);
				int tabH = btn->height();
				QRect gap;
				if (insertIndex > 0)
				{
					if (auto* prev = m_tabButtons[insertIndex - 1])
					{
						const QRect r = prev->geometry();
						gap = QRect(r.x() + r.width() + tab_strip::kTabSpacing, r.y(), tabW, r.height());
					}
				}
				else if (insertIndex + 1 < m_tabButtons.size())
				{
					if (auto* next = m_tabButtons[insertIndex + 1])
					{
						const QRect r = next->geometry();
						gap = QRect(r.x() - tabW - tab_strip::kTabSpacing, r.y(), tabW, r.height());
					}
				}
				if (!gap.isValid())
				{
					if (tabH <= 0)
					{
						tabH = tab_strip::kTabButtonHeight;
					}
					gap = QRect(tab_strip::kTabStripMargin, tabStripContentY(), tabW, tabH);
				}
				btn->setGeometry(gap);
				btn->show();
				btn->raise();
			}
			else
			{
				m_tabRow->insertWidget(insertIndex, btn);
			}
		}
		setActiveTab(info.tabId);
		scheduleCaptionHitCacheRefresh();
	}

	void ShellWindow::moveTab(qint64 tabId, int insertIndex)
	{
		if (tabId == kHomeTabId)
		{
			return;
		}
		int from = -1;
		for (int i = 0; i < m_tabs.size(); ++i)
		{
			if (m_tabs[i].tabId == tabId)
			{
				from = i;
				break;
			}
		}
		if (from < 0 || m_tabs[from].isHome)
		{
			return;
		}
		insertIndex = tab_strip::clampClientInsertIndex(insertIndex, m_tabs.size());
		if (tab_strip::isNoOpMove(from, insertIndex))
		{
			return; // same slot (before/after self)
		}
		const TabInfo moved = m_tabs.takeAt(from);
		insertIndex = tab_strip::adjustInsertAfterTake(from, insertIndex);
		insertIndex = tab_strip::clampClientInsertIndex(insertIndex, m_tabs.size());
		m_tabs.insert(insertIndex, moved);
		rebuildTabs();
		setActiveTab(tabId);
	}

	int ShellWindow::tabInsertIndexAt(QPoint globalPos) const
	{
		// Midpoint insert: based on cursor X vs packed tab midpoints (not hit-tests).
		if (!m_titleBar || m_tabs.isEmpty())
		{
			return 1;
		}
		std::vector<int> widths;
		widths.reserve(static_cast<size_t>(m_tabs.size()));
		QHash<qint64, int> byId;
		for (auto* btn : m_tabButtons)
		{
			if (btn)
			{
				byId.insert(btn->info().tabId, btn->width());
			}
		}
		for (const auto& t : m_tabs)
		{
			widths.push_back(byId.value(t.tabId, tab_strip::kTabButtonFallbackWidth));
		}
		const int localX = m_titleBar->mapFromGlobal(globalPos).x();
		return tab_strip::midpointInsertIndex(localX, widths);
	}

	void ShellWindow::removeTab(qint64 tabId)
	{
		if (tabId == kHomeTabId)
		{
			return;
		}
		if (m_embed && m_embed->has(tabId))
		{
			m_embed->unbind(tabId);
		}
		const bool wasActive = (m_activeTabId == tabId);
		for (int i = 0; i < m_tabs.size(); ++i)
		{
			if (m_tabs[i].tabId == tabId)
			{
				m_tabs.removeAt(i);
				break;
			}
		}
		m_activationHistory.removeAll(tabId);
		removeTabButton(tabId);
		if (wasActive)
		{
			setActiveTab(previousActivationTarget(tabId));
			return;
		}
		syncWorkspace();
		scheduleCaptionHitCacheRefresh();
	}

	void ShellWindow::setActiveTab(qint64 tabId)
	{
		if (!findTab(tabId))
		{
			tabId = kHomeTabId;
		}
		pushActivationHistory(tabId);
		m_activeTabId = tabId;
		for (auto* b : m_tabButtons)
		{
			b->setActive(b->info().tabId == tabId);
		}
		syncWorkspace();
		if (auto* t = findTab(tabId); t && t->session && !t->isHome)
		{
			t->session->requestActivate(tabId);
			raise();
			activateWindow();
		}
	}

	void ShellWindow::pushActivationHistory(qint64 tabId)
	{
		std::vector<int64_t> hist;
		hist.reserve(static_cast<size_t>(m_activationHistory.size()));
		for (qint64 id : m_activationHistory)
		{
			hist.push_back(id);
		}
		tab_strip::pushMru(hist, tabId);
		m_activationHistory.clear();
		for (int64_t id : hist)
		{
			m_activationHistory.push_back(id);
		}
	}

	qint64 ShellWindow::previousActivationTarget(qint64 closingTabId) const
	{
		std::vector<int64_t> hist;
		hist.reserve(static_cast<size_t>(m_activationHistory.size()));
		for (qint64 id : m_activationHistory)
		{
			hist.push_back(id);
		}
		std::vector<int64_t> existing;
		existing.reserve(static_cast<size_t>(m_tabs.size()));
		for (const auto& t : m_tabs)
		{
			existing.push_back(t.tabId);
		}
		return tab_strip::previousActivationTarget(hist, existing, closingTabId);
	}

	TabInfo* ShellWindow::findTab(qint64 tabId)
	{
		for (auto& t : m_tabs)
		{
			if (t.tabId == tabId)
			{
				return &t;
			}
		}
		return nullptr;
	}

	const TabInfo* ShellWindow::findTab(qint64 tabId) const
	{
		for (const auto& t : m_tabs)
		{
			if (t.tabId == tabId)
			{
				return &t;
			}
		}
		return nullptr;
	}

	void ShellWindow::syncEmbedToActive()
	{
		syncWorkspace();
	}

	void ShellWindow::runTabDrag(qint64 tabId, QPoint localHotSpot)
	{
		ShellApp* app = m_app;
		const QPointer<ShellWindow> self(this);
		if (app)
		{
			app->beginTabDrag(this, tabId, localHotSpot);
		}
		auto* mime = new QMimeData;
		mime->setData(QString::fromUtf8(kTabMimeType), QByteArray::number(tabId));
		auto* drag = new QDrag(app ? static_cast<QObject*>(app) : qApp);
		drag->setMimeData(mime);
		QPixmap empty(1, 1);
		empty.fill(Qt::transparent);
		drag->setPixmap(empty);
		drag->setHotSpot(QPoint(0, 0));
		const QPixmap arrowPm = plainArrowDragCursorPixmap();
		drag->setDragCursor(arrowPm, Qt::MoveAction);
		drag->setDragCursor(arrowPm, Qt::CopyAction);
		drag->setDragCursor(arrowPm, Qt::LinkAction);
		drag->setDragCursor(arrowPm, Qt::IgnoreAction);
		QApplication::setOverrideCursor(Qt::ArrowCursor);
		const CaptionHitPauseGuard captionHitPause;
		if (app)
		{
			app->flushDeferredShellDestroysExcept(self.data());
		}
		QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
#ifdef Q_OS_WIN
		ReleaseCapture();
		if (QWindow* wh = windowHandle(); wh && wh->handle())
		{
			SetCapture(reinterpret_cast<HWND>(wh->winId()));
		}
#endif
		if (app)
		{
			app->beginOleTabDrag();
		}
		const auto drop = drag->exec(Qt::MoveAction);
		if (app)
		{
			app->endOleTabDrag();
		}
		QApplication::restoreOverrideCursor();
		if (!self)
		{
			if (app)
			{
				app->endTabDrag(/*tearOrMerge=*/false);
			}
			return;
		}
		if (m_app && m_app->isDragAutoMerged())
		{
			emit dropIndicatorsClearRequested();
			clearDropInsertIndicator();
			if (!m_app->isAutoMergeAnimating())
			{
				m_app->endTabDrag(/*tearOrMerge=*/false);
			}
			return;
		}
		const QRect previewGeom = m_app ? m_app->tearOutPreviewGeometry() : QRect(QCursor::pos() - QPoint(40, 20), size());
		emit dropIndicatorsClearRequested();
		clearDropInsertIndicator();
		if (drop == Qt::IgnoreAction)
		{
			if (m_app && m_app->isTabDragDropHandled())
			{
				m_app->endTabDrag(/*tearOrMerge=*/false);
				return;
			}
			const bool cancelled = m_app && m_app->consumeDragCancelled();
			const QPoint releasePos = QCursor::pos();
			ShellWindow* zoneShell = m_app ? m_app->previewZoneShellAtGlobal() : nullptr;
			if (!cancelled && zoneShell == this && m_app)
			{
				if (!(hasTabYieldPreview() && commitTabYieldPreview()))
				{
					int insertIndex = yieldInsertIndex();
					if (insertIndex < 0)
					{
						insertIndex = tabInsertIndexAt(releasePos);
					}
					moveTab(tabId, insertIndex);
				}
				m_app->noteTabDragDropHandled();
				m_app->endTabDrag(/*tearOrMerge=*/false);
			}
			else if (!cancelled && zoneShell && zoneShell != this && m_app)
			{
				int insertIndex = zoneShell->yieldInsertIndex();
				if (insertIndex < 0)
				{
					insertIndex = zoneShell->tabInsertIndexAt(releasePos);
				}
				m_app->noteTabDragDropHandled();
				m_app->mergeTab(tabId, zoneShell, insertIndex);
				m_app->endTabDrag(/*tearOrMerge=*/false);
			}
			else if (!cancelled && hasTabYieldPreview() && m_app && m_app->shouldSuppressTearOutAt(releasePos))
			{
				commitTabYieldPreview();
				m_app->noteTabDragDropHandled();
				m_app->endTabDrag(/*tearOrMerge=*/false);
			}
			else if (cancelled || (m_app && m_app->shouldSuppressTearOutAt(releasePos))
					 || (m_app && tab_strip::shouldCancelTearOutOverWindowButtons(m_app->isReleaseOverWindowButtons(releasePos))))
			{
				if (m_app)
				{
					m_app->endTabDrag(/*tearOrMerge=*/false);
				}
			}
			else if (!cancelled && m_app && drag::dragSnapZoneAt(releasePos).zone == snap::Zone::Maximize)
			{
				m_app->noteTearOutMaximizeNext();
				m_app->endTabDrag(/*tearOrMerge=*/true);
				emit tabTearOutRequested(tabId, QRect());
			}
			else
			{
				if (m_app)
				{
					m_app->endTabDrag(/*tearOrMerge=*/true);
				}
				emit tabTearOutRequested(tabId, previewGeom);
			}
		}
		else if (m_app)
		{
			m_app->endTabDrag(/*tearOrMerge=*/false);
		}
	}

	void ShellWindow::takeTabsFrom(ShellWindow* other, const QList<qint64>& tabIds)
	{
		for (qint64 id : tabIds)
		{
			if (id == kHomeTabId)
			{
				continue;
			}
			for (int i = 0; i < other->m_tabs.size(); ++i)
			{
				if (other->m_tabs[i].tabId == id)
				{
					EmbedContainer::transferBinding(other->embedContainer(), m_embed, id);
					m_tabs.push_back(other->m_tabs[i]);
					other->m_tabs.removeAt(i);
					other->m_activationHistory.removeAll(id);
					break;
				}
			}
		}
		if (!other->findTab(other->m_activeTabId))
		{
			other->setActiveTab(other->previousActivationTarget(0));
		}
		else
		{
			other->rebuildTabs();
			other->syncWorkspace();
		}
		rebuildTabs();
		if (clientTabCount() > 0)
		{
			setActiveTab(m_tabs.last().tabId);
		}
		else
		{
			setActiveTab(kHomeTabId);
		}
	}

	void ShellWindow::setSessionUnhealthy(ClientSession* session, bool unhealthy)
	{
		if (!session)
		{
			return;
		}
		for (auto& t : m_tabs)
		{
			if (t.session == session)
			{
				t.unhealthy = unhealthy;
			}
		}
		for (auto* btn : m_tabButtons)
		{
			if (!btn || btn->info().session != session)
			{
				continue;
			}
			TabInfo info = btn->info();
			info.unhealthy = unhealthy;
			btn->setInfo(info);
		}
	}

	void ShellWindow::markSessionCrashed(ClientSession* session)
	{
		if (!session)
		{
			return;
		}
		bool touchedActive = false;
		for (auto& t : m_tabs)
		{
			if (t.session != session)
			{
				continue;
			}
			if (m_embed && m_embed->has(t.tabId))
			{
				m_embed->unbind(t.tabId);
			}
			t.session = nullptr;
			t.unhealthy = false;
			t.crashed = true;
			if (t.tabId == m_activeTabId)
			{
				touchedActive = true;
			}
		}
		for (auto* btn : m_tabButtons)
		{
			if (!btn || btn->info().session != session)
			{
				continue;
			}
			TabInfo info = btn->info();
			info.session = nullptr;
			info.unhealthy = false;
			info.crashed = true;
			btn->setInfo(info);
		}
		if (touchedActive)
		{
			syncWorkspace();
		}
		else
		{
			scheduleCaptionHitCacheRefresh();
		}
	}

	void ShellWindow::forceClose()
	{
		m_forceClosing = true;
		clearDropInsertIndicator();
		if (m_embed)
		{
			m_embed->reset();
		}
		close();
	}

	void ShellWindow::closeEvent(QCloseEvent* event)
	{
		if (m_forceClosing)
		{
			QMainWindow::closeEvent(event);
			return;
		}
		// Route through ShellApp so tabs/sessions/shells_ stay consistent.
		event->ignore();
		emit shellCloseRequested(this);
	}
} // namespace mps::host
