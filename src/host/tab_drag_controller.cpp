#include "tab_drag_controller.hpp"

#include "shell_app.hpp"
#include "tab_strip.hpp"

#include <QApplication>
#include <QCoreApplication>
#include <QCursor>
#include <QEasingCurve>
#include <QEvent>
#include <QGuiApplication>
#include <QKeyEvent>
#include <QPainter>
#include <QParallelAnimationGroup>
#include <QPropertyAnimation>
#include <QScreen>
#include <QTimer>
#include <QWidget>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

namespace mps::host
{
	TabDragController::TabDragController(ShellApp* app, QObject* parent)
		: QObject(parent)
		, m_app(app)
	{
		// Tool windows: no QWidget parent (ShellApp is QObject-only). Owned explicitly.
		m_tearOutPreview = new TearOutPreview(nullptr);
		m_tearOutPreview->hide();
		m_tabDragGhost = new TabDragGhost(nullptr);
		m_tabDragGhost->hide();
		m_snapPreview = new SnapPreview(nullptr);
		m_snapPreview->hide();
		m_dragDropSink = new TabDragDropSink();
		m_dragDropSink->installEventFilter(m_app);
		m_dragVisualTimer = new QTimer(this);
		m_dragVisualTimer->setInterval(16);
		connect(m_dragVisualTimer, &QTimer::timeout, m_app, &ShellApp::updateTabDragVisuals);
	}

	TabDragController::~TabDragController()
	{
		delete m_tearOutPreview;
		m_tearOutPreview = nullptr;
		delete m_tabDragGhost;
		m_tabDragGhost = nullptr;
		delete m_dragDropSink;
		m_dragDropSink = nullptr;
	}

	void TabDragController::beginTabDrag(ShellWindow* source, qint64 tabId, QPoint localHotSpot)
	{
		if (!source || tabId == kHomeTabId)
		{
			return;
		}
		m_dragActive = true;
		m_previewTarget.clear();
		m_dragDropHandled = false;
		m_dragCancelled = false;
		m_dragAutoMerged = false;
		m_tearOutMaximizePending = false;
		m_autoMergeAnimActive = false;
		m_pendingMergeTarget.clear();
		m_pendingMergeSource.clear();
		m_pendingMergeTabId = 0;
		m_pendingMergeIndex = -1;
		m_tearOutDetached = false;
		m_ghostSnapBackActive = false;
		m_dragForbiddenCursor = false;
		m_dragMoveWholeShell = tab_strip::shouldMoveWholeShellOnTearOut(source->clientTabCount());
		m_dragSource = source;
		m_dragTabId = tabId;
		m_dragResumeTabId = 0;
		m_dragPreviewSize = source->size();
		m_dragTabWidth = 0;
		m_dragSourceSavedGeometry = source->geometry();
		m_dragWindowHotSpot = QCursor::pos() - source->frameGeometry().topLeft();
		// Sole Client tab: follow immediately (no leave-slop dead zone). A second
		// drag-to-merge after release must move the shell from the first pixel.
		if (m_dragMoveWholeShell)
		{
			m_tearOutDetached = true;
			source->setWindowOpacity(0.92);
			// Accept drops on the full shell so OLE does not show Forbidden when the
			// cursor is over content/ribbon (strip-only targets are too narrow).
			for (auto& s : m_app->m_shells)
			{
				if (s)
				{
					s->setAcceptDrops(true);
				}
			}
		}
		showDragDropSink(true);
#ifdef Q_OS_WIN
		// Clear Esc transition bit so a prior Esc press is not mistaken for cancel.
		GetAsyncKeyState(VK_ESCAPE);
#endif

		for (const auto& t : source->tabs())
		{
			if (t.tabId == tabId)
			{
				if (t.session)
				{
					t.session->setDragSuppress(true);
				}
				break;
			}
		}

		// Snapshot tab face + content BEFORE hiding / switching away.
		const QSize tabLogicalSize = source->tabButtonSize(tabId);
		m_dragTabWidth = tabLogicalSize.width() > 0 ? tabLogicalSize.width() : tab_strip::kTabButtonFallbackWidth;
		const QPixmap tabGhostPm = source->grabTabButton(tabId);
		m_tabDragFace = tabGhostPm;
		source->setYieldFacePixmap(tabGhostPm);
		QPixmap contentSnap;
		if (source->embedContainer())
		{
			contentSnap = source->embedContainer()->grabContent(tabId, m_dragPreviewSize);
		}

		if (m_dragMoveWholeShell)
		{
			// Chrome last-tab: keep the Client tab active; the real shell is the feedback.
			source->setTabDragHidden(tabId, false);
			source->setActiveTab(tabId);
		}
		else
		{
			source->setTabDragHidden(tabId, true);
			// While dragging, show the previous tab's content in the source shell.
			if (source->activeTabId() == tabId)
			{
				m_dragResumeTabId = tabId;
				const qint64 next = source->previousActivationTarget(tabId);
				if (next != tabId)
				{
					source->setActiveTab(next);
				}
			}
		}

		if (m_tabDragGhost)
		{
			const QSize contentSz = tabLogicalSize.isValid() ? tabLogicalSize : QSize(m_dragTabWidth, tab_strip::kTabButtonHeight);
			m_tabDragGhost->setTabPixmap(tabGhostPm, contentSz);
			// Press-point hotspot: keep grab point under the cursor while free-
			// following. Strip mode still pins content top to the tab row (see below).
			const QPoint origin = m_tabDragGhost->contentOrigin();
			int hx = localHotSpot.x();
			int hy = localHotSpot.y();
			if (hx <= 0)
			{
				hx = contentSz.width() / 2;
			}
			if (hy <= 0)
			{
				hy = contentSz.height() / 2;
			}
			hx = qBound(4, hx, qMax(4, contentSz.width() - 4));
			hy = qBound(2, hy, qMax(2, contentSz.height() - 2));
			m_tabGhostHotSpot = QPoint(origin.x() + hx, origin.y() + hy);
			m_tabDragGhost->hide();
		}
		// Fallback hotspot if geometry must be estimated without a visible ghost.
		const int previewHx = qBound(16,
									 int(double(m_tabGhostHotSpot.x() - (m_tabDragGhost ? m_tabDragGhost->contentOrigin().x() : 0))
										 * double(m_dragPreviewSize.width()) / qMax(1, m_dragTabWidth)),
									 m_dragPreviewSize.width() - 16);
		m_dragHotSpot = QPoint(previewHx, TearOutPreview::kFramePad + TearOutPreview::kTitleBarHeight / 2);

		if (m_tearOutPreview)
		{
			if (m_dragMoveWholeShell)
			{
				m_tearOutPreview->hide();
				m_tearOutPreview->setContentPixmap({});
			}
			else
			{
				m_tearOutPreview->setContentPixmap(contentSnap);
				m_tearOutPreview->resize(m_dragPreviewSize);
				m_tearOutPreview->hide();
			}
		}
		qApp->installEventFilter(m_app);
		if (m_dragVisualTimer)
		{
			m_dragVisualTimer->start();
		}
		m_app->updateTabDragVisuals();
	}

	void TabDragController::endTabDrag(bool tearOrMerge)
	{
		if (!m_dragActive)
		{
			if (!oleTabDragActive() && !m_autoMergeAnimActive)
			{
				m_app->flushPendingDestroyList();
			}
			return;
		}
		qApp->removeEventFilter(m_app);
		if (m_dragVisualTimer)
		{
			m_dragVisualTimer->stop();
		}
		if (m_ghostSnapAnim)
		{
			m_ghostSnapAnim->stop();
		}
		if (m_autoMergeAnim)
		{
			QObject::disconnect(m_autoMergeAnim, nullptr, this, nullptr);
			m_autoMergeAnim->stop();
			m_autoMergeAnim->deleteLater();
			m_autoMergeAnim = nullptr;
		}
		m_autoMergeAnimActive = false;
		m_finishAutoMergeGuard = false;
		m_pendingMergeTarget.clear();
		m_pendingMergeSource.clear();
		m_pendingMergeTabId = 0;
		m_pendingMergeIndex = -1;
		m_ghostSnapBackActive = false;
		m_tearOutDetached = false;
		const bool moveWholeShell = m_dragMoveWholeShell;
		const QRect savedGeo = m_dragSourceSavedGeometry;
		// Keep preview + tab ghost visible across tear-out until the new shell
		// has painted its tab. Restoring the source strip here would flash the
		// dragged tab back into the old window.
		if (!tearOrMerge)
		{
			if (m_snapPreview)
			{
				m_snapPreview->hide();
			}
			if (m_tearOutPreview)
			{
				m_tearOutPreview->hide();
				m_tearOutPreview->setContentPixmap({});
			}
			if (m_tabDragGhost)
			{
				m_tabDragGhost->hide();
				m_tabDragGhost->setPixmap({});
			}
			m_app->clearAllTabYieldPreviews(/*keepDragTabHidden=*/false);
		}

		ShellWindow* source = m_dragSource;
		const qint64 tabId = m_dragTabId;
		const qint64 resumeId = m_dragResumeTabId;
		const bool dropHandled = m_dragDropHandled;

		m_dragActive = false;
		m_previewTarget.clear();
		m_dragSource = nullptr;
		m_dragTabId = 0;
		m_dragResumeTabId = 0;
		m_dragDropHandled = false;
		m_dragTabWidth = 0;
		m_tabDragFace = {};
		m_dragMoveWholeShell = false;
		m_dragSourceSavedGeometry = {};
		m_dragWindowHotSpot = {};
		m_dragAutoMerged = false;
		showDragDropSink(false);

		if (moveWholeShell)
		{
			for (auto& s : m_app->m_shells)
			{
				if (s)
				{
					s->setAcceptDrops(false);
				}
			}
		}

		if (!source)
		{
			m_app->flushCreatesDeferredDuringDrag();
			return;
		}

		source->setWindowOpacity(1.0);

		source->healRenderSurface();

		ClientSession* session = nullptr;
		bool stillHere = false;
		for (const auto& t : source->tabs())
		{
			if (t.tabId == tabId)
			{
				stillHere = true;
				session = t.session;
				break;
			}
		}
		if (session)
		{
			session->setDragSuppress(false);
		}

		if (stillHere && !tearOrMerge)
		{
			source->setTabDragHidden(tabId, false);
			// Reorder already activated the tab; cancel/no-move → restore dragged tab.
			if (!dropHandled && resumeId == tabId)
			{
				source->setActiveTab(tabId);
			}
			else if (!dropHandled && moveWholeShell)
			{
				source->setActiveTab(tabId);
				if (savedGeo.isValid())
				{
					source->setGeometry(savedGeo);
				}
			}
		}
		else if (stillHere && tearOrMerge && moveWholeShell)
		{
			// Drop outside: keep window where it was dragged; unhide/activate tab.
			source->setTabDragHidden(tabId, false);
			source->setActiveTab(tabId);
		}
		m_app->clearAllDropIndicators();
		// Spec S5: emit deferred CreateSubWindow after drag ends (and suppress is cleared).
		m_app->flushCreatesDeferredDuringDrag();

		// Flush shells that became empty mid-drag. One extra event-loop spin:
		// exec() has returned, but the platform drag teardown (cursor cleanup,
		// OLE releases) can still run posted events touching the drag source.
		if (!m_app->m_shellsPendingDestroy.isEmpty() && !oleTabDragActive())
		{
			QTimer::singleShot(0, m_app,
							   [this]()
							   {
								   m_app->flushPendingDestroyList();
							   });
		}
	}

	void TabDragController::tearOutTab(ShellWindow* source, qint64 tabId, QRect suggestedGeometry)
	{
		if (!source || tabId == kHomeTabId)
		{
			return;
		}
		// Spec §7.2 / Chrome last-tab: sole Client tab already moved the real shell.
		// Do not spawn a second shell or transfer the embed.
		if (tab_strip::shouldMoveWholeShellOnTearOut(source->clientTabCount()))
		{
			m_app->clearAllDropIndicators();
			m_app->clearAllTabYieldPreviews(/*keepDragTabHidden=*/true);
			source->setTabDragHidden(tabId, false);
			source->setActiveTab(tabId);
			source->setWindowOpacity(1.0);
			source->healRenderSurface();
			if (m_tearOutPreview)
			{
				m_tearOutPreview->hide();
				m_tearOutPreview->setContentPixmap({});
			}
			if (m_tabDragGhost)
			{
				m_tabDragGhost->hide();
				m_tabDragGhost->setPixmap({});
			}
			source->raise();
			source->activateWindow();
			return;
		}
		TabInfo moved;
		bool found = false;
		for (const auto& t : source->tabs())
		{
			if (t.tabId == tabId)
			{
				moved = t;
				found = true;
				break;
			}
		}
		if (!found || moved.isHome)
		{
			return;
		}
		m_app->clearAllDropIndicators();
		// Released in a snap zone (drag-to-top): create the shell maximized.
		const bool maximizeNext = m_tearOutMaximizePending;
		m_tearOutMaximizePending = false;
		// Keep HWND visible for reparent; preview still covers the transition.
		const quintptr wid = EmbedContainer::transferBinding(source->embedContainer(), nullptr, tabId);
		// Remove while the strip is still collapsed so restoring layout cannot
		// flash the dragged tab back into the source row.
		source->removeTab(tabId);
		source->clearTabYieldPreview(/*keepDragTabHidden=*/true);
		for (auto& s : m_app->m_shells)
		{
			if (s && s.get() != source)
			{
				s->clearTabYieldPreview();
			}
		}
		m_app->m_tabToShell.remove(tabId);

		QPoint pos = suggestedGeometry.topLeft();
		if (pos.isNull())
		{
			pos = QCursor::pos() - QPoint(40, 20);
		}
		QSize sz = suggestedGeometry.size();
		if (!sz.isValid() || sz.width() < 200 || sz.height() < 150)
		{
			sz = m_dragPreviewSize.isValid() ? m_dragPreviewSize : QSize(960, 640);
		}

		// Create hidden, embed first, then show — preview stays on top until first paints.
		auto* neu = m_app->createShell(pos, sz, /*showNow=*/false);
		m_app->m_tabToShell.insert(tabId, neu);
		if (neu->embedContainer() && wid)
		{
			neu->embedContainer()->bind(tabId, wid);
		}
		neu->addTab(moved);
		if (moved.session)
		{
			moved.session->notifyReattachment(neu->shellId());
			moved.session->requestActivate(tabId);
		}
		if (neu->embedContainer() && wid)
		{
			neu->embedContainer()->resyncActive();
		}
		if (m_tearOutPreview && !maximizeNext)
		{
			m_tearOutPreview->setGeometry(QRect(pos, sz));
			if (!m_tearOutPreview->isVisible())
			{
				m_tearOutPreview->show();
			}
			m_tearOutPreview->raise();
		}
		if (maximizeNext)
		{
			neu->showMaximized();
		}
		else
		{
			neu->show();
		}
		neu->raise();
		neu->activateWindow();
		if (neu->embedContainer())
		{
			neu->embedContainer()->resyncActive();
		}
		if (m_tearOutPreview)
		{
			m_tearOutPreview->hide();
			m_tearOutPreview->setContentPixmap({});
		}
		if (m_tabDragGhost)
		{
			m_tabDragGhost->hide();
			m_tabDragGhost->setPixmap({});
		}
		m_app->destroyShellIfEmpty(source);
	}

	void TabDragController::mergeTab(qint64 tabId, ShellWindow* target, int insertIndex)
	{
		if (!target)
		{
			return;
		}
		auto* source = m_app->m_tabToShell.value(tabId, nullptr);
		if (!tab_strip::canMergeTab(tabId, tabId == kHomeTabId, source != nullptr, source == target))
		{
			return;
		}
		TabInfo moved;
		for (const auto& t : source->tabs())
		{
			if (t.tabId == tabId)
			{
				moved = t;
				break;
			}
		}
		if (!moved.tabId || moved.isHome)
		{
			return;
		}
		m_app->clearAllDropIndicators();
		// Remove+insert+clear-yield must paint as one frame: with updates live a
		// new button is briefly shown at its provisional geometry, then the
		// whole strip is re-laid-out (visible flash + animation snap).
		source->beginTabStripUpdate();
		target->beginTabStripUpdate();
		// Keep the target yield gap open until the tab button is inserted into it,
		// otherwise the strip packs then the tab pops in (hide/show on mouse up).
		const quintptr wid = EmbedContainer::transferBinding(source->embedContainer(), target->embedContainer(), tabId);
		source->removeTab(tabId);
		source->clearTabYieldPreview();
		m_app->m_tabToShell.insert(tabId, target);
		if (insertIndex < 0)
		{
			target->addTab(moved);
		}
		else
		{
			target->insertTab(moved, insertIndex);
		}
		target->setTabDragHidden(tabId, false);
		target->clearTabYieldPreview();
		target->endTabStripUpdate();
		source->endTabStripUpdate();
		if (m_tabDragGhost)
		{
			m_tabDragGhost->hide();
			m_tabDragGhost->setPixmap({});
		}
		if (moved.session)
		{
			moved.session->notifyReattachment(target->shellId());
			moved.session->requestActivate(tabId);
		}
		if (target->embedContainer() && wid)
		{
			target->embedContainer()->resyncActive();
		}
		target->raise();
		target->activateWindow();
		// destroyShellIfEmpty defers destruction while a drag/merge animation
		// is active (see m_shellsPendingDestroy); endTabDrag flushes it.
		m_app->destroyShellIfEmpty(source);
	}

	void TabDragController::noteTabDragDropHandled()
	{
		m_dragDropHandled = true;
	}

	void TabDragController::noteTearOutMaximizeNext()
	{
		m_tearOutMaximizePending = true;
	}

	bool TabDragController::consumeDragCancelled()
	{
		pollEscapeCancel();
		const bool cancelled = m_dragCancelled;
		m_dragCancelled = false;
		return cancelled;
	}

	void TabDragController::beginOleTabDrag()
	{
		++m_oleTabDragDepth;
	}

	void TabDragController::endOleTabDrag()
	{
		if (m_oleTabDragDepth > 0)
		{
			--m_oleTabDragDepth;
		}
		if (m_oleTabDragDepth == 0 && !m_dragActive && !m_autoMergeAnimActive)
		{
			m_app->flushPendingDestroyList();
		}
	}

	bool TabDragController::oleTabDragActive() const
	{
		return m_oleTabDragDepth > 0;
	}

	ShellWindow* TabDragController::previewZoneShellAtGlobal()
	{
		const QPoint g = QCursor::pos();
		ShellWindow* zone = m_app->tabDropZoneShellAtGlobal(g);
		// Preview/release band is wider than the auto-merge commit band: the gap
		// and parked face appear early, release merges there, but auto-merge still
		// uses the exact/18x8 hit in tryCommitMagneticAutoMerge().
		if (!zone)
		{
			for (const auto& shell : m_app->m_shells)
			{
				if (!shell || !shell->isVisible())
				{
					continue;
				}
				if (m_dragMoveWholeShell && shell.get() == m_dragSource)
				{
					continue;
				}
				if (shell->isNearTabDropZone(g, 48, 32))
				{
					zone = shell.get();
					break;
				}
			}
		}
		// Hysteresis: once a shell has opened its yield gap, keep previewing it
		// until the cursor is clearly away. The whole-shell source follows the
		// cursor, so the cursor can sit well inside that window while its tab is
		// still next to the target strip.
		if (!zone && m_previewTarget && m_previewTarget->hasTabYieldPreview() && m_previewTarget->isNearTabDropZone(g, 64, 40))
		{
			zone = m_previewTarget.data();
		}
		if (zone && zone != m_dragSource)
		{
			m_previewTarget = zone;
		}
		else
		{
			m_previewTarget.clear();
		}
		return zone;
	}

	void TabDragController::pollEscapeCancel()
	{
#ifdef Q_OS_WIN
		// Windows OLE DoDragDrop often never delivers Qt KeyPress for Esc.
		if (m_dragAutoMerged || m_autoMergeAnimActive)
		{
			return;
		}
		const SHORT esc = GetAsyncKeyState(VK_ESCAPE);
		if ((esc & 0x8000) || (esc & 0x0001))
		{
			if (!m_dragCancelled)
			{
				m_dragCancelled = true;
				startGhostSnapBack();
			}
		}
#endif
	}

	void TabDragController::showDragDropSink(bool on)
	{
		if (!m_dragDropSink)
		{
			return;
		}
		if (!on)
		{
			m_dragDropSink->hide();
			return;
		}
		if (auto* sink = static_cast<TabDragDropSink*>(m_dragDropSink))
		{
			sink->follow(QCursor::pos());
		}
	}

	bool TabDragController::isDragDropSink(QObject* watched) const
	{
		return m_dragDropSink && watched == m_dragDropSink;
	}

	void TabDragController::requestAbortOleDrag()
	{
#ifdef Q_OS_WIN
		// End DoDragDrop without a mouse release (magnetic auto-merge).
		// Scoped to our drag session: pollEscapeCancel ignores Esc while m_dragAutoMerged.
		if (!m_dragActive || !m_dragAutoMerged)
		{
			return;
		}
		INPUT in[2] = {};
		in[0].type = INPUT_KEYBOARD;
		in[0].ki.wVk = VK_ESCAPE;
		in[1].type = INPUT_KEYBOARD;
		in[1].ki.wVk = VK_ESCAPE;
		in[1].ki.dwFlags = KEYEVENTF_KEYUP;
		SendInput(2, in, sizeof(INPUT));
		// Clear transition bit so a later beginTabDrag does not see a stale Esc edge.
		GetAsyncKeyState(VK_ESCAPE);
#endif
	}

	void TabDragController::tryCommitMagneticAutoMerge()
	{
		// Spec + docs: magnetic auto-merge is for sole-Client whole-shell only.
		if (!m_dragMoveWholeShell)
		{
			return;
		}
		if (!m_dragActive || m_dragAutoMerged || m_dragDropHandled || m_dragCancelled || m_ghostSnapBackActive || m_autoMergeAnimActive)
		{
			return;
		}
		if (m_dragTabId == 0)
		{
			return;
		}
		const QPoint g = QCursor::pos();
		ShellWindow* otherShell = m_app->tabDropZoneShellAtGlobal(g);
		if (!otherShell || otherShell == m_dragSource || !otherShell->hasTabYieldPreview())
		{
			return;
		}
		// Do not auto-merge while aiming at chrome buttons (cancel zone).
		if (tab_strip::shouldCancelTearOutOverWindowButtons(m_app->isReleaseOverWindowButtons(g)))
		{
			return;
		}

		// Whole-shell merge is always a guest drop: use the cursor for the final
		// slot, not a yield order that the dead zone may have intentionally held.
		int insertIndex = otherShell->tabInsertIndexAt(g);
		if (insertIndex < 0)
		{
			insertIndex = otherShell->yieldInsertIndex();
		}

		const qint64 tabId = m_dragTabId;
		ShellWindow* source = m_dragSource;
		m_dragAutoMerged = true;
		noteTabDragDropHandled();
		showDragDropSink(false);
		// Keep target yield open during the settle animation.
		m_app->clearAllDropIndicators();
		for (auto& s : m_app->m_shells)
		{
			if (s && s.get() != otherShell)
			{
				s->clearTabYieldPreview();
			}
		}
		if (m_tearOutPreview)
		{
			m_tearOutPreview->hide();
		}

		startAutoMergeAnimation(source, otherShell, tabId, insertIndex);
		requestAbortOleDrag();
	}

	void TabDragController::startAutoMergeAnimation(ShellWindow* source, ShellWindow* target, qint64 tabId, int insertIndex)
	{
		m_pendingMergeTarget = target;
		m_pendingMergeSource = source;
		m_pendingMergeTabId = tabId;
		m_pendingMergeIndex = insertIndex;
		m_autoMergeAnimActive = true;
		m_finishAutoMergeGuard = false;

		if (m_autoMergeAnim)
		{
			QObject::disconnect(m_autoMergeAnim, nullptr, this, nullptr);
			m_autoMergeAnim->stop();
			m_autoMergeAnim->deleteLater();
			m_autoMergeAnim = nullptr;
		}

		constexpr int kMs = 200;
		const QRect slot = target ? target->tabDragSlotGlobalRect(tabId) : QRect();
		m_autoMergeAnim = new QParallelAnimationGroup(this);
		connect(m_autoMergeAnim, &QParallelAnimationGroup::finished, this, &TabDragController::finishAutoMergeAnimation);

		// Whole-shell drag: do NOT animate the real window. It is a layered
		// top-level hosting a cross-process child HWND; animating geometry and
		// opacity together makes the settle visibly jitter (most obvious on a
		// slow approach). Hide it and fly only the tab ghost into the slot.
		if (source && m_app->shellStillAlive(source) && m_dragMoveWholeShell)
		{
			if (m_tearOutPreview)
			{
				m_tearOutPreview->hide();
				m_tearOutPreview->setWindowOpacity(1.0);
				m_tearOutPreview->setContentPixmap({});
			}

			QRect tabStart = source->tabDragSlotGlobalRect(tabId);
			if (!tabStart.isValid())
			{
				// Fallback when the source tab rect is briefly unavailable: approximate
				// Home width + strip margin (not a layout SSOT).
				constexpr int kApproxHomeAndMargin = 78;
				constexpr int kApproxTabTop = 6;
				const QSize ts = source->tabButtonSize(tabId);
				tabStart = QRect(source->mapToGlobal(QPoint(kApproxHomeAndMargin, kApproxTabTop)),
								 ts.isValid() ? ts
											  : QSize(m_dragTabWidth > 0 ? m_dragTabWidth : tab_strip::kTabGhostDefaultWidth,
													  tab_strip::kTabButtonHeight));
			}

			if (m_tabDragGhost)
			{
				// The target strip already shows a yield face; the flying ghost
				// would be a second copy of the same tab. Hide the parked face and
				// let the ghost be the only moving one.
				if (target)
				{
					target->setYieldFacePixmap(QPixmap());
				}
				const QPixmap tabSnap = source->grabTabButton(tabId);
				const QSize tabSz = source->tabButtonSize(tabId);
				m_tabDragGhost->setTabPixmap(tabSnap.isNull() ? QPixmap() : tabSnap, tabSz.isValid() ? tabSz : tabStart.size());
				const QPoint origin = m_tabDragGhost->contentOrigin();
				const QRect tabGhostStart(tabStart.topLeft() - origin, m_tabDragGhost->size());
				const QRect tabGhostEnd = slot.isValid() ? QRect(slot.topLeft() - origin, m_tabDragGhost->size()) : tabGhostStart;
				m_tabDragGhost->setGeometry(tabGhostStart);
				m_tabDragGhost->show();
				m_tabDragGhost->raise();
				if (slot.isValid())
				{
					auto* tabGeo = new QPropertyAnimation(m_tabDragGhost, "geometry", m_autoMergeAnim);
					tabGeo->setDuration(kMs);
					tabGeo->setEasingCurve(QEasingCurve::InOutCubic);
					tabGeo->setStartValue(tabGhostStart);
					tabGeo->setEndValue(tabGhostEnd);
					m_autoMergeAnim->addAnimation(tabGeo);
				}
			}

			// Hide only after the ghost is up, so the transition has no blank frame.
			source->hide();
			m_autoMergeAnim->start();
			return;
		}

		if (m_tabDragGhost && slot.isValid())
		{
			if (m_tearOutPreview)
			{
				m_tearOutPreview->hide();
			}
			const QPoint origin = m_tabDragGhost->contentOrigin();
			const QRect end(slot.topLeft() - origin, m_tabDragGhost->size());
			const QRect startGeo = m_tabDragGhost->isVisible() ? m_tabDragGhost->geometry()
															   : QRect(QCursor::pos() - origin - QPoint(40, 10), m_tabDragGhost->size());
			if (!m_tabDragGhost->isVisible())
			{
				m_tabDragGhost->setGeometry(startGeo);
				m_tabDragGhost->show();
			}
			m_tabDragGhost->raise();

			auto* geo = new QPropertyAnimation(m_tabDragGhost, "geometry", m_autoMergeAnim);
			geo->setDuration(kMs);
			geo->setEasingCurve(QEasingCurve::InOutCubic);
			geo->setStartValue(m_tabDragGhost->geometry());
			geo->setEndValue(end);
			m_autoMergeAnim->addAnimation(geo);
			m_autoMergeAnim->start();
			return;
		}

		finishAutoMergeAnimation();
	}

	void TabDragController::finishAutoMergeAnimation()
	{
		if (m_finishAutoMergeGuard)
		{
			return;
		}
		if (!m_autoMergeAnimActive && m_pendingMergeTabId == 0)
		{
			return;
		}
		m_finishAutoMergeGuard = true;
		m_autoMergeAnimActive = false;
		if (m_autoMergeAnim)
		{
			QObject::disconnect(m_autoMergeAnim, nullptr, this, nullptr);
			m_autoMergeAnim->deleteLater();
			m_autoMergeAnim = nullptr;
		}

		const qint64 tabId = m_pendingMergeTabId;
		ShellWindow* target = m_pendingMergeTarget.data();
		const int insertIndex = m_pendingMergeIndex;
		ShellWindow* source = m_pendingMergeSource.data();
		if (!source)
		{
			source = m_dragSource;
		}
		m_pendingMergeTabId = 0;
		m_pendingMergeTarget.clear();
		m_pendingMergeSource.clear();
		m_pendingMergeIndex = -1;

		if (m_tabDragGhost)
		{
			m_tabDragGhost->hide();
		}
		if (m_tearOutPreview)
		{
			m_tearOutPreview->hide();
			m_tearOutPreview->setWindowOpacity(1.0);
			m_tearOutPreview->setContentPixmap({});
		}
		m_app->clearAllDropIndicators();

		if (source && m_app->shellStillAlive(source))
		{
			source->setWindowOpacity(1.0);
			if (source->isVisible())
			{
				source->healRenderSurface();
			}
		}

		bool merged = false;
		if (tabId != 0 && target && m_app->shellStillAlive(target))
		{
			mergeTab(tabId, target, insertIndex);
			merged = m_app->shellForTab(tabId) == target;
		}

		// The whole-shell animation hid the source window before merging. If the
		// merge did not happen, bring it back instead of leaving an invisible shell.
		if (!merged && source && m_app->shellStillAlive(source) && !source->isVisible())
		{
			source->setWindowOpacity(1.0);
			source->show();
			source->healRenderSurface();
		}

		if (source && !m_app->shellStillAlive(source))
		{
			m_dragSource = nullptr;
		}

		if (m_dragActive)
		{
			endTabDrag(/*tearOrMerge=*/false);
		}
		m_finishAutoMergeGuard = false;
	}

	void TabDragController::startGhostSnapBack()
	{
		if (!m_dragSource || m_dragTabId == 0)
		{
			finishGhostSnapBack();
			return;
		}
		if (m_tearOutPreview)
		{
			m_tearOutPreview->hide();
		}
		m_tearOutDetached = false;

		if (m_dragMoveWholeShell)
		{
			// Snap the real shell back to its pre-drag geometry (no TearOutPreview).
			if (m_tabDragGhost)
			{
				m_tabDragGhost->hide();
			}
			m_dragSource->setWindowOpacity(1.0);
			m_dragSource->healRenderSurface();
			const QRect start = m_dragSource->geometry();
			const QRect end = m_dragSourceSavedGeometry.isValid() ? m_dragSourceSavedGeometry : start;
			m_ghostSnapBackActive = true;
			if (!m_ghostSnapAnim)
			{
				m_ghostSnapAnim = new QPropertyAnimation(this);
				m_ghostSnapAnim->setDuration(160);
				m_ghostSnapAnim->setEasingCurve(QEasingCurve::InOutCubic);
				connect(m_ghostSnapAnim, &QPropertyAnimation::finished, this, &TabDragController::finishGhostSnapBack);
			}
			m_ghostSnapAnim->stop();
			m_ghostSnapAnim->setTargetObject(m_dragSource);
			m_ghostSnapAnim->setPropertyName("geometry");
			m_ghostSnapAnim->setStartValue(start);
			m_ghostSnapAnim->setEndValue(end);
			m_ghostSnapAnim->start();
			return;
		}

		if (!m_tabDragGhost)
		{
			finishGhostSnapBack();
			return;
		}

		QRect target = m_dragSource->tabDragSlotGlobalRect(m_dragTabId);
		if (!target.isValid())
		{
			finishGhostSnapBack();
			return;
		}
		// Keep ghost size; snap content into the slot (account for shadow pad).
		const QPoint origin = m_tabDragGhost->contentOrigin();
		const QSize ghostSize = m_tabDragGhost->size();
		const QRect end(target.topLeft() - origin, ghostSize);
		const QRect start = m_tabDragGhost->geometry();

		m_ghostSnapBackActive = true;
		if (!m_tabDragGhost->isVisible())
		{
			m_tabDragGhost->show();
		}
		m_tabDragGhost->raise();

		if (!m_ghostSnapAnim)
		{
			m_ghostSnapAnim = new QPropertyAnimation(m_tabDragGhost, "geometry", this);
			m_ghostSnapAnim->setDuration(160);
			m_ghostSnapAnim->setEasingCurve(QEasingCurve::InOutCubic);
			connect(m_ghostSnapAnim, &QPropertyAnimation::finished, this, &TabDragController::finishGhostSnapBack);
		}
		m_ghostSnapAnim->stop();
		m_ghostSnapAnim->setTargetObject(m_tabDragGhost);
		m_ghostSnapAnim->setPropertyName("geometry");
		m_ghostSnapAnim->setStartValue(start);
		m_ghostSnapAnim->setEndValue(end);
		m_ghostSnapAnim->start();
	}

	void TabDragController::finishGhostSnapBack()
	{
		m_ghostSnapBackActive = false;
		if (m_tabDragGhost)
		{
			m_tabDragGhost->hide();
		}
		if (m_dragSource)
		{
			m_dragSource->setWindowOpacity(1.0);
			m_dragSource->healRenderSurface();
		}
		// Keep source yield until endTabDrag so slot stays stable during anim; clear others.
		for (auto& s : m_app->m_shells)
		{
			if (s && s.get() != m_dragSource)
			{
				s->clearTabYieldPreview();
				s->clearDropInsertIndicator();
			}
		}
	}
} // namespace mps::host