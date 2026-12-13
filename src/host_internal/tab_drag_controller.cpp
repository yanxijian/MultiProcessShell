#include "tab_drag_controller.hpp"

#include "drag_snap.hpp"
#include "embed_container.hpp"
#include "shell_app.hpp"
#include "tab_strip.hpp"

#include <QApplication>
#include <QCoreApplication>
#include <QCursor>
#include <QDragMoveEvent>
#include <QDropEvent>
#include <QEasingCurve>
#include <QEvent>
#include <QGuiApplication>
#include <QKeyEvent>
#include <QMimeData>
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
		m_dragDropSink->installEventFilter(this);
		m_dragVisualTimer = new QTimer(this);
		m_dragVisualTimer->setInterval(16);
		connect(m_dragVisualTimer, &QTimer::timeout, this, &TabDragController::updateTabDragVisuals);
	}

	TabDragController::~TabDragController()
	{
		// Detach the application-wide drag filter before teardown (the strip drop
		// filters live on the shells, which ShellApp destroys before this controller).
		if (qApp)
		{
			qApp->removeEventFilter(this);
		}
		delete m_tearOutPreview;
		m_tearOutPreview = nullptr;
		delete m_tabDragGhost;
		m_tabDragGhost = nullptr;
		delete m_snapPreview;
		m_snapPreview = nullptr;
		delete m_dragDropSink;
		m_dragDropSink = nullptr;
	}

	bool TabDragController::eventFilter(QObject* watched, QEvent* event)
	{
		// Esc during tab drag → cancel (browser-style), do not tear out.
		// Note: on Windows, OLE DnD often swallows KeyPress; see pollEscapeCancel_().
		if (m_dragActive && (event->type() == QEvent::KeyPress || event->type() == QEvent::ShortcutOverride))
		{
			auto* ke = static_cast<QKeyEvent*>(event);
			if (ke->key() == Qt::Key_Escape)
			{
				if (m_dragAutoMerged)
				{
					return false; // abort OLE only; merge already committed
				}
				if (!m_dragCancelled)
				{
					m_dragCancelled = true;
					startGhostSnapBack();
				}
				return false; // let QDrag / OLE also abort
			}
		}

		// Caption strip still uses ShellWindow's own filter for system-move.
		if (event->type() == QEvent::MouseButtonPress)
		{
			return QObject::eventFilter(watched, event);
		}

		auto* shell = m_app->shellFromStripDropTarget(watched);
		const bool fromSink = isDragDropSink(watched);
		if (!shell && !fromSink)
		{
			return QObject::eventFilter(watched, event);
		}

		if (event->type() == QEvent::DragLeave)
		{
			// Do not clear yield here: Qt often sends DragLeave immediately before Drop,
			// and clearing would lose the insert index / reopen the gap under the ghost.
			if (shell)
			{
				shell->clearDropInsertIndicator();
			}
			return false;
		}

		if (event->type() == QEvent::DragEnter || event->type() == QEvent::DragMove)
		{
			auto* de = static_cast<QDragMoveEvent*>(event);
			if (!de->mimeData()->hasFormat(QString::fromUtf8(kTabMimeType)))
			{
				return false;
			}
			// Magnetic merge already committed: the 200 ms settle animation owns
			// the source window. Letting OLE moves keep chasing the cursor makes
			// slow approaches visibly fight the animation.
			if (m_dragAutoMerged || m_autoMergeAnimActive)
			{
				de->accept();
				return true;
			}
			// OLE DragMove can run without the 16 ms timer (Windows modal drag
			// loop). Whole-shell must detach here, otherwise the target preview
			// branch is never reached and no yield gap opens while dragging.
			if (m_dragMoveWholeShell && m_dragActive)
			{
				m_tearOutDetached = true;
			}
			QPoint dropGlobal = QCursor::pos();
			if (auto* w = qobject_cast<QWidget*>(watched))
			{
				dropGlobal = w->mapToGlobal(de->position().toPoint());
			}
			const qint64 tabId = de->mimeData()->data(QString::fromUtf8(kTabMimeType)).toLongLong();
			const int guestW = m_dragTabWidth > 0
								   ? m_dragTabWidth
								   : (m_tabDragGhost ? m_tabDragGhost->contentSize().width() : tab_strip::kTabButtonFallbackWidth);
			const int hotX = m_tabGhostHotSpot.x() - (m_tabDragGhost ? m_tabDragGhost->contentOrigin().x() : 0);

			// Whole-shell tear-out / cursor sink: resolve merge by strip geometry.
			if (fromSink || (m_dragMoveWholeShell && m_tearOutDetached))
			{
				const QPoint g = QCursor::pos();
				// Keep the shell under the cursor on every OLE move (not only the 16ms
				// timer) so the pointer never drifts onto a non-accepting widget.
				if (m_dragMoveWholeShell && m_dragSource && m_tearOutDetached)
				{
					const QPoint topLeft = g - m_dragWindowHotSpot;
					if (m_dragSource->frameGeometry().topLeft() != topLeft)
					{
						m_dragSource->move(topLeft);
					}
				}
				ShellWindow* zone = previewZoneShellAtGlobal();
				for (auto& s : m_app->m_shells)
				{
					if (!s)
					{
						continue;
					}
					if (zone && s.get() == zone)
					{
						continue;
					}
					s->clearDropInsertIndicator();
					if (s.get() == m_dragSource && m_tearOutDetached && !m_dragMoveWholeShell && m_dragTabId != 0)
					{
						// Keep the source gap; the tab itself stays hidden.
						s->setTabDragHidden(m_dragTabId, true);
					}
					else
					{
						s->clearTabYieldPreview(/*keepDragTabHidden=*/s.get() == m_dragSource && !m_dragMoveWholeShell);
					}
				}
				if (!zone || zone == m_dragSource)
				{
					// Only a whole-shell drag keeps its sole tab visible. A normal
					// tab drag also reaches this branch via the drop sink; unhiding
					// there fights collapseTornOutTabSlot every frame (visible tab
					// flicker at the source strip).
					if (m_dragMoveWholeShell && m_dragSource && m_dragTabId != 0)
					{
						m_dragSource->beginTabStripUpdate();
						m_dragSource->setTabDragHidden(m_dragTabId, false);
						m_dragSource->endTabStripUpdate();
					}
					// Accept MoveAction (not IgnoreAction): Windows OLE shows the
					// forbidden cursor for ignored drops even with a custom Ignore pixmap.
					de->setDropAction(Qt::MoveAction);
					de->accept();
					return true;
				}
				// No preview face is parked on the target; keep the source tab
				// visible until the merge commits.
				zone->clearDropInsertIndicator();
				zone->previewTabYieldAtCursor(tabId, dropGlobal, guestW, hotX);
				showDragDropSink(false);
				if (m_tabDragGhost)
				{
					m_tabDragGhost->hide();
				}
				de->setDropAction(Qt::MoveAction);
				de->accept();
				if (m_dragMoveWholeShell)
				{
					tryCommitMagneticAutoMerge();
				}
				return true;
			}

			// Only one shell shows strip feedback at a time.
			for (auto& s : m_app->m_shells)
			{
				if (!s || s.get() == shell)
				{
					continue;
				}
				s->clearDropInsertIndicator();
				s->clearTabYieldPreview();
			}

			if (m_dragSource && shell == m_dragSource && tabId == m_dragTabId)
			{
				if (m_tearOutDetached)
				{
					// Keep the source gap and update it on every OLE move; collapsing
					// here made the gap close/open only as the 16 ms timer caught up.
					m_dragSource->setTabDragHidden(tabId, true);
					m_dragSource->previewTabYieldAtCursor(tabId, QCursor::pos(), 0, hotX);
					showDragDropSink(false);
					if (m_tabDragGhost)
					{
						m_tabDragGhost->hide();
					}
					de->setDropAction(Qt::MoveAction);
					de->accept();
					return true;
				}
				shell->previewTabYieldAtCursor(tabId, QCursor::pos(), 0, hotX);
				showDragDropSink(false);
				if (m_tabDragGhost)
				{
					m_tabDragGhost->hide();
				}
			}
			else
			{
				if (m_dragSource && m_dragSource != shell)
				{
					if (m_tearOutDetached && !m_dragMoveWholeShell)
					{
						m_dragSource->setTabDragHidden(tabId, true);
					}
					else
					{
						m_dragSource->clearTabYieldPreview(/*keepDragTabHidden=*/!m_dragMoveWholeShell);
					}
				}
				// Merge target: live tab yield, not only a blue bar.
				shell->clearDropInsertIndicator();
				shell->previewTabYieldAtCursor(tabId, dropGlobal, guestW, hotX);
				showDragDropSink(false);
				if (m_tabDragGhost)
				{
					m_tabDragGhost->hide();
				}
				if (m_tearOutPreview)
				{
					m_tearOutPreview->hide();
				}
				if (m_dragMoveWholeShell)
				{
					tryCommitMagneticAutoMerge();
				}
			}
			de->acceptProposedAction();
			return true;
		}
		if (event->type() == QEvent::Drop)
		{
			auto* de = static_cast<QDropEvent*>(event);
			if (!de->mimeData()->hasFormat(QString::fromUtf8(kTabMimeType)))
			{
				return false;
			}
			if (m_dragAutoMerged || m_dragDropHandled)
			{
				de->acceptProposedAction();
				return true;
			}
			const qint64 tabId = de->mimeData()->data(QString::fromUtf8(kTabMimeType)).toLongLong();
			QPoint dropGlobal = QCursor::pos();
			if (auto* w = qobject_cast<QWidget*>(watched))
			{
				dropGlobal = w->mapToGlobal(de->position().toPoint());
			}

			ShellWindow* dropShell = shell;
			if (fromSink || (m_dragMoveWholeShell && m_tearOutDetached))
			{
				ShellWindow* zone = previewZoneShellAtGlobal();
				if (zone)
				{
					// Source or other strip under the cursor: fall through to
					// reorder / merge. (Previously zone==source tore out again.)
					dropShell = zone;
				}
				else
				{
					const QPoint releasePos = QCursor::pos();
					// Spec §5.2: release over min/max/close → cancel (restore), not keep.
					if (tab_strip::shouldCancelTearOutOverWindowButtons(m_app->isReleaseOverWindowButtons(releasePos)))
					{
						m_app->clearAllDropIndicators();
						m_app->clearAllTabYieldPreviews();
						if (m_dragSource && m_app->shellStillAlive(m_dragSource) && m_dragSourceSavedGeometry.isValid())
						{
							m_dragSource->setGeometry(m_dragSourceSavedGeometry);
							m_dragSource->setWindowOpacity(1.0);
							m_dragSource->healRenderSurface();
						}
						noteTabDragDropHandled();
						de->acceptProposedAction();
						return true;
					}
					// Dragged to the screen's top edge: maximize (Aero-snap style).
					// Strip merge (resolved above) always wins over snapping.
					if (m_dragSource && m_app->shellStillAlive(m_dragSource)
						&& drag::dragSnapZoneAt(releasePos).zone == snap::Zone::Maximize)
					{
						m_app->clearAllDropIndicators();
						m_app->clearAllTabYieldPreviews();
						if (m_dragMoveWholeShell)
						{
							m_dragSource->setWindowOpacity(1.0);
							m_dragSource->healRenderSurface();
							m_dragSource->showMaximized();
						}
						else
						{
							noteTearOutMaximizeNext();
							tearOutTab(m_dragSource, m_dragTabId, {});
						}
						noteTabDragDropHandled();
						de->acceptProposedAction();
						return true;
					}
					if (!m_dragMoveWholeShell && m_dragSource && m_dragTabId != 0)
					{
						m_app->clearAllDropIndicators();
						const QRect geom = m_app->tearOutPreviewGeometry();
						noteTabDragDropHandled();
						tearOutTab(m_dragSource, m_dragTabId, geom);
						de->acceptProposedAction();
						return true;
					}
					// Whole-shell: no other strip — keep the moved shell as-is.
					m_app->clearAllDropIndicators();
					m_app->clearAllTabYieldPreviews();
					noteTabDragDropHandled();
					de->acceptProposedAction();
					return true;
				}
			}

			// Guest merges resolve the final slot from the release cursor: the live
			// yield order may be deliberately lagging behind by the dead zone.
			const bool guestDrop = m_dragSource && m_dragSource != dropShell;
			int insertIndex = guestDrop ? dropShell->tabInsertIndexAt(dropGlobal) : dropShell->yieldInsertIndex();
			if (insertIndex < 0)
			{
				insertIndex = dropShell->tabInsertIndexAt(dropGlobal);
			}
			// Capture before clears — yield layout must not be required after this.
			const int mergeIndex = insertIndex;
			auto* source = m_app->shellForTab(tabId);
			if (!source)
			{
				m_app->clearAllDropIndicators();
				m_app->clearAllTabYieldPreviews();
				de->acceptProposedAction();
				return true;
			}
			if (source == dropShell)
			{
				// The yield dead zone may intentionally lag behind the cursor.
				// Only commit it when it matches the release slot; otherwise use
				// the cursor-derived index so a local reorder never lands one slot off.
				const int cursorIndex = dropShell->tabInsertIndexAt(dropGlobal);
				const bool yieldMatches = dropShell->hasTabYieldPreview() && dropShell->yieldInsertIndex() == cursorIndex;
				if (!(yieldMatches && dropShell->commitTabYieldPreview()))
				{
					m_app->clearAllDropIndicators();
					m_app->clearAllTabYieldPreviews();
					dropShell->moveTab(tabId, cursorIndex);
				}
				else
				{
					m_app->clearAllDropIndicators();
				}
				noteTabDragDropHandled();
				de->acceptProposedAction();
				return true;
			}
			m_app->clearAllDropIndicators();
			mergeTab(tabId, dropShell, mergeIndex);
			noteTabDragDropHandled();
			de->acceptProposedAction();
			return true;
		}
		return QObject::eventFilter(watched, event);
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
		qApp->installEventFilter(this);
		if (m_dragVisualTimer)
		{
			m_dragVisualTimer->start();
		}
		updateTabDragVisuals();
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
		qApp->removeEventFilter(this);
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

	void TabDragController::updateTabDragVisuals()
	{
		if (!m_dragActive || m_dragAutoMerged || m_autoMergeAnimActive)
		{
			return;
		}
		pollEscapeCancel();
		if (m_ghostSnapBackActive)
		{
			return;
		}
		if (m_dragCancelled)
		{
			if (m_tearOutPreview)
			{
				m_tearOutPreview->hide();
			}
			if (m_snapPreview)
			{
				m_snapPreview->hide();
			}
			m_app->clearAllDropIndicators();
			return;
		}
		const QPoint g = QCursor::pos();
		const bool overStripEarly = m_app->tabDropZoneShellAtGlobal(g) != nullptr;
		if (overStripEarly)
		{
			showDragDropSink(false);
		}
		else
		{
			showDragDropSink(true);
			if (auto* sink = static_cast<TabDragDropSink*>(m_dragDropSink))
			{
				sink->follow(g);
			}
		}

		// Forbidden cursor over window min/max/close (not a drop target).
		// Whole-shell drag accepts Move everywhere under the moving window; never
		// flip to Forbidden (OLE + overlapping chrome would flash the red circle).
		const bool forbidden = !m_dragMoveWholeShell && m_app->isReleaseOverWindowButtons(g);
		if (forbidden != m_dragForbiddenCursor)
		{
			m_dragForbiddenCursor = forbidden;
			if (QApplication::overrideCursor())
			{
				QApplication::changeOverrideCursor(forbidden ? Qt::ForbiddenCursor : Qt::ArrowCursor);
			}
		}

		ShellWindow* zoneShell = m_app->tabDropZoneShellAtGlobal(g);
		const bool overStrip = zoneShell != nullptr;
		const bool overSourceStrip = zoneShell != nullptr && zoneShell == m_dragSource;
		const bool nearLeave =
			m_dragSource && m_dragSource->isNearTabDropZone(g, tab_strip::kTearOutLeaveSlopV, tab_strip::kTearOutLeaveSlopH);

		const bool wasDetached = m_tearOutDetached;
		if (m_dragMoveWholeShell)
		{
			// Stay detached for the whole drag (merge is other-shell strip hover/drop).
			m_tearOutDetached = true;
		}
		else
		{
			m_tearOutDetached = tab_strip::nextTearOutDetached(wasDetached, overStrip, nearLeave, overSourceStrip);
		}
		// Source strip suppress is applied in the TearOutPreview transition below
		// (!wasDetached) so hide/collapse and the floating tab appear together.
		// Do not clearTabYieldPreview every frame while detached — that restores
		// the full row and fights collapseTornOutTabSlot.

		// Drag-to-top snap preview (Aero-style maximize). Strip merge feedback
		// always wins — never arm a snap zone while a strip target is under the
		// cursor. Whole-shell drags are always detached: they snap too.
		if (m_tearOutDetached)
		{
			const snap::Result snapZone = m_app->tabDropZoneShellAtGlobal(g) != nullptr ? snap::Result{} : drag::dragSnapZoneAt(g);
			if (snapZone.zone == snap::Zone::Maximize)
			{
				m_snapPreview->showAt(snapZone.targetRect);
			}
			else
			{
				m_snapPreview->hide();
			}
		}
		else
		{
			m_snapPreview->hide();
		}

		const int contentHotX = m_tabGhostHotSpot.x() - (m_tabDragGhost ? m_tabDragGhost->contentOrigin().x() : 0);

		// The tab always stays under the cursor. Window preview is an extra layer
		// while detached — never replace/hide the tab ghost for it.
		auto positionTabGhost = [&](bool pinToStrip, ShellWindow* stripShell, bool bumpZ)
		{
			if (!m_tabDragGhost)
			{
				return;
			}
			const QPoint origin = m_tabDragGhost->contentOrigin();
			const int contentW = m_tabDragGhost->contentSize().width();
			int left = g.x() - m_tabGhostHotSpot.x();
			// Free-follow: press point stays under the cursor (avoids downward bias).
			int top = g.y() - m_tabGhostHotSpot.y();
			if (pinToStrip && stripShell)
			{
				// On strip: lock content top to the tab row; X still follows.
				top = stripShell->tabRowTopGlobal() - origin.y();
				const QRect band = stripShell->tabStripGlobalRect();
				if (band.isValid())
				{
					const int contentLeft = g.x() - contentHotX;
					const int clampedContentLeft = qBound(band.left(), contentLeft, band.right() - contentW);
					left = clampedContentLeft - origin.x();
				}
			}
			if (m_tabDragGhost->pos() != QPoint(left, top))
			{
				m_tabDragGhost->move(left, top);
			}
			const bool needShow = !m_tabDragGhost->isVisible();
			if (needShow)
			{
				m_tabDragGhost->show();
			}
			// Raising every frame fights the window preview and flickers on Win/DPI.
			if (bumpZ || needShow)
			{
				m_tabDragGhost->raise();
			}
		};

		if (m_dragMoveWholeShell)
		{
			if (m_tearOutPreview)
			{
				m_tearOutPreview->hide();
			}
			if (!m_tearOutDetached)
			{
				if (wasDetached && m_dragSource)
				{
					m_dragSource->setWindowOpacity(1.0);
					m_dragSource->healRenderSurface();
					if (m_dragTabId != 0)
					{
						m_dragSource->setTabDragHidden(m_dragTabId, false);
					}
				}
				ShellWindow* stripShell = previewZoneShellAtGlobal();
				if (!stripShell)
				{
					stripShell = m_dragSource;
				}
				// Sole Client tab stays visible on the real shell — do not run source
				// yield (that hides the only Client tab and leaves Home alone).
				if (m_dragSource)
				{
					m_dragSource->clearTabYieldPreview();
					if (m_dragTabId != 0)
					{
						m_dragSource->setTabDragHidden(m_dragTabId, false);
					}
				}
				for (auto& s : m_app->m_shells)
				{
					if (s && s.get() != m_dragSource)
					{
						s->clearDropInsertIndicator();
						s->clearTabYieldPreview();
					}
				}
				if (m_tabDragGhost)
				{
					m_tabDragGhost->hide();
				}
				return;
			}

			// Detached: move the real shell (Chrome last-tab). Capture hotspot once
			// so the window does not jump under the cursor.
			if (!wasDetached && m_dragSource)
			{
				m_app->clearAllDropIndicators();
				m_dragSource->clearTabYieldPreview();
				if (m_dragTabId != 0)
				{
					m_dragSource->setTabDragHidden(m_dragTabId, false);
				}
				m_dragWindowHotSpot = g - m_dragSource->frameGeometry().topLeft();
				m_dragSource->setWindowOpacity(0.92);
			}
			ShellWindow* otherShell = previewZoneShellAtGlobal();
			const int guestW = m_dragTabWidth > 0 ? m_dragTabWidth : tab_strip::kTabButtonFallbackWidth;
			if (m_dragSource)
			{
				if (m_dragTabId != 0)
				{
					// No preview face on the target: the source tab stays visible
					// until the merge actually commits.
					m_dragSource->setTabDragHidden(m_dragTabId, false);
				}
				const QPoint topLeft = g - m_dragWindowHotSpot;
				if (m_dragSource->frameGeometry().topLeft() != topLeft)
				{
					m_dragSource->move(topLeft);
				}
				// Stay behind the merge target so the dest yield gap is visible.
				if (!otherShell || otherShell == m_dragSource)
				{
					m_dragSource->raise();
				}
			}
			if (otherShell && otherShell != m_dragSource && m_dragTabId != 0)
			{
				for (auto& s : m_app->m_shells)
				{
					if (s && s.get() != otherShell)
					{
						s->clearTabYieldPreview();
						s->clearDropInsertIndicator();
					}
				}
				otherShell->clearDropInsertIndicator();
				otherShell->previewTabYieldAtCursor(m_dragTabId, g, guestW, contentHotX);
				if (m_tabDragGhost)
				{
					m_tabDragGhost->hide();
				}
				tryCommitMagneticAutoMerge();
			}
			else
			{
				if (m_tabDragGhost)
				{
					m_tabDragGhost->hide();
				}
				for (auto& s : m_app->m_shells)
				{
					if (s && s.get() != m_dragSource)
					{
						s->clearTabYieldPreview();
						s->clearDropInsertIndicator();
					}
				}
			}
			return;
		}

		if (!m_tearOutDetached)
		{
			if (wasDetached)
			{
				if (m_tearOutPreview)
				{
					m_tearOutPreview->hide();
				}
				if (m_tabDragGhost)
				{
					m_tabDragGhost->hide();
				}
			}
			else if (m_tabDragGhost)
			{
				m_tabDragGhost->hide();
			}
			ShellWindow* stripShell = previewZoneShellAtGlobal();
			if (!stripShell)
			{
				stripShell = m_dragSource;
			}

			if (m_dragSource && m_dragTabId != 0)
			{
				if (!stripShell && nearLeave)
				{
					stripShell = m_dragSource;
				}
				const int guestW = m_dragTabWidth > 0
									   ? m_dragTabWidth
									   : (m_tabDragGhost ? m_tabDragGhost->contentSize().width() : tab_strip::kTabButtonFallbackWidth);
				if (stripShell == m_dragSource)
				{
					for (auto& s : m_app->m_shells)
					{
						if (s && s.get() != m_dragSource)
						{
							s->clearDropInsertIndicator();
							s->clearTabYieldPreview();
						}
					}
					// Reclaiming the source strip: drop floating chrome first so
					// yield and TearOutPreview do not coexist.
					if (m_tearOutPreview)
					{
						m_tearOutPreview->hide();
					}
					if (m_tabDragGhost)
					{
						m_tabDragGhost->hide();
					}
					m_dragSource->previewTabYieldAtCursor(m_dragTabId, g, 0, contentHotX);
				}
				else if (stripShell)
				{
					m_dragSource->clearTabYieldPreview(/*keepDragTabHidden=*/true);
					stripShell->clearDropInsertIndicator();
					stripShell->previewTabYieldAtCursor(m_dragTabId, g, guestW, contentHotX);
				}
			}
			return;
		}

		// Detached: if the cursor is over another shell's strip, pin the ghost
		// into that yield gap and drop the window preview — otherwise the dest
		// row shows an empty hole until mouse-up inserts the real tab.
		{
			// Keep the source gap and let it re-order while the cursor is still
			// over/near the source strip (tear-out without release).
			if (m_dragSource && m_dragTabId != 0 && !m_dragMoveWholeShell
				&& (m_dragSource->isOverTabDropZone(g) || m_dragSource->isNearTabDropZone(g, 48, 32)))
			{
				m_dragSource->setTabDragHidden(m_dragTabId, true);
				m_dragSource->previewTabYieldAtCursor(m_dragTabId, g, 0, contentHotX);
			}
			ShellWindow* mergeShell = previewZoneShellAtGlobal();
			if (mergeShell && mergeShell != m_dragSource && m_dragTabId != 0)
			{
				if (m_tearOutPreview)
				{
					m_tearOutPreview->hide();
				}
				if (m_dragSource && m_dragTabId != 0)
				{
					// Keep the source gap; only hide the tab button.
					m_dragSource->setTabDragHidden(m_dragTabId, true);
				}
				for (auto& s : m_app->m_shells)
				{
					if (s && s.get() != mergeShell)
					{
						s->clearDropInsertIndicator();
						if (s.get() != m_dragSource)
						{
							s->clearTabYieldPreview();
						}
					}
				}
				const int guestW = m_dragTabWidth > 0
									   ? m_dragTabWidth
									   : (m_tabDragGhost ? m_tabDragGhost->contentSize().width() : tab_strip::kTabButtonFallbackWidth);
				mergeShell->clearDropInsertIndicator();
				mergeShell->previewTabYieldAtCursor(m_dragTabId, g, guestW, contentHotX);
				if (m_tabDragGhost)
				{
					m_tabDragGhost->hide();
				}
				return;
			}
		}

		// Detached: tab ghost + window preview appear together; keep source gap.
		if (!wasDetached)
		{
			m_app->clearAllDropIndicators();
			if (m_dragSource && m_dragTabId != 0 && !m_dragSource->hasTabYieldPreview())
			{
				const QRect srcTab = m_dragSource->tabDragSlotGlobalRect(m_dragTabId);
				if (srcTab.isValid())
				{
					m_dragSource->previewTabYieldAtCursor(m_dragTabId, srcTab.center(), 0, contentHotX);
				}
			}
			for (auto& s : m_app->m_shells)
			{
				if (s && s.get() != m_dragSource)
				{
					s->clearTabYieldPreview();
				}
			}
		}
		else if (m_dragSource && m_dragTabId != 0)
		{
			m_dragSource->setTabDragHidden(m_dragTabId, true);
		}
		positionTabGhost(/*pinToStrip=*/false, nullptr, /*bumpZ=*/!wasDetached);
		if (m_tearOutPreview && m_tabDragGhost)
		{
			const QPoint o = m_tabDragGhost->contentOrigin();
			const QRect tabContent(m_tabDragGhost->pos() + o, m_tabDragGhost->contentSize());
			const bool previewNeedShow = !m_tearOutPreview->isVisible();
			m_tearOutPreview->alignToTabContent(tabContent);
			if (previewNeedShow || !wasDetached)
			{
				m_tearOutPreview->raise();
				m_tabDragGhost->raise();
			}
		}
	}

	bool TabDragController::cancelIfSessionDead(ShellWindow* source, qint64 tabId)
	{
		if (!source)
		{
			return false;
		}
		for (const auto& t : source->tabs())
		{
			if (t.tabId == tabId && t.session)
			{
				if (!canMigrateTab(t.session->state()))
				{
					source->setTabDragHidden(tabId, false);
					m_app->clearAllTabYieldPreviews(/*keepDragTabHidden=*/false);
					m_app->clearAllDropIndicators();
					return true;
				}
				return false;
			}
		}
		return false;
	}

	void TabDragController::tearOutTab(ShellWindow* source, qint64 tabId, QRect suggestedGeometry)
	{
		if (!source || tabId == kHomeTabId)
		{
			return;
		}
		if (cancelIfSessionDead(source, tabId))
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
		if (cancelIfSessionDead(source, tabId))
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
		if (!zone && m_app->isCursorOccludedByExternal())
		{
			// An external window covers the cursor: never preview/merge through it.
			// The fallback + hysteresis below are geometry-only and would re-introduce
			// the occluded shell, so bail out before reaching them.
			m_previewTarget.clear();
			return nullptr;
		}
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