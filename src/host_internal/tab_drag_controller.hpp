#ifndef __MPS_HOST_TAB_DRAG_CONTROLLER_H__
#define __MPS_HOST_TAB_DRAG_CONTROLLER_H__

#include "shell_window.hpp"
#include "snap_zone.hpp"
#include "tear_out_preview.hpp"

#include <QObject>
#include <QPainter>
#include <QPixmap>
#include <QPoint>
#include <QPointer>
#include <QRect>
#include <QSize>

class QParallelAnimationGroup;
class QPropertyAnimation;
class QTimer;

namespace mps::host
{
	class ShellApp;

	/// Topmost OLE hit target that follows the cursor so Windows never falls back
	/// to the native "no drop" / forbidden cursor over HWND gaps or the desktop.
	class TabDragDropSink final : public QWidget
	{
	public:
		TabDragDropSink()
		{
			setWindowFlags(Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint | Qt::WindowDoesNotAcceptFocus);
			setAttribute(Qt::WA_ShowWithoutActivating);
			setAttribute(Qt::WA_TranslucentBackground);
			setAttribute(Qt::WA_NoSystemBackground);
			setAcceptDrops(true);
			resize(72, 72);
			hide();
		}

		void follow(QPoint global)
		{
			const QPoint tl = global - QPoint(width() / 2, height() / 2);
			if (pos() != tl)
			{
				move(tl);
			}
			if (!isVisible())
			{
				show();
			}
			raise();
		}

	protected:
		void paintEvent(QPaintEvent*) override
		{
			// Nearly invisible but hittable — fully transparent HWNDs often miss OLE hits.
			QPainter p(this);
			p.fillRect(rect(), QColor(0, 0, 0, 1));
		}
	};

	/// Tab-drag orchestration extracted from ShellApp (phase C). Owns the drag
	/// session state and the floating drag visuals; ShellApp owns this object and
	/// remains the public entry point (beginTabDrag / endTabDrag / tearOutTab /
	/// mergeTab forward here). Mutual friend: the controller reads ShellApp's
	/// private shell/tab maps and calls its private clearAllTabYieldPreviews;
	/// ShellApp reads the controller's private drag state during the transition.
	/// Does NOT own ShellWindow. Window geometry / opacity / maximize are called
	/// directly on the pre-existing ShellWindow drag surface (no new callbacks).
	class TabDragController final : public QObject
	{
		Q_OBJECT
		friend class ShellApp;

	public:
		explicit TabDragController(ShellApp* app, QObject* parent = nullptr);
		~TabDragController() override;

		void beginTabDrag(ShellWindow* source, qint64 tabId, QPoint localHotSpot = {});
		void endTabDrag(bool tearOrMerge);
		void tearOutTab(ShellWindow* source, qint64 tabId, QRect suggestedGeometry);
		void mergeTab(qint64 tabId, ShellWindow* target, int insertIndex = -1);
		void noteTabDragDropHandled();
		void noteTearOutMaximizeNext();
		[[nodiscard]] bool consumeDragCancelled();
		void beginOleTabDrag();
		void endOleTabDrag();
		[[nodiscard]] bool oleTabDragActive() const;
		/// Strip target for preview/merge; non-const (writes m_previewTarget hysteresis).
		[[nodiscard]] ShellWindow* previewZoneShellAtGlobal();

	protected:
		bool eventFilter(QObject* watched, QEvent* event) override;

	private:
		void updateTabDragVisuals();
		void pollEscapeCancel();
		/// Hung/dead client: skip the cross-process SetParent (it could block the
		/// Host thread). Returns true and snaps the tab back when the session is
		/// Unhealthy/Dead — no transfer, no new shell.
		bool cancelIfSessionDead(ShellWindow* source, qint64 tabId);
		void startGhostSnapBack();
		void finishGhostSnapBack();
		void tryCommitMagneticAutoMerge();
		void startAutoMergeAnimation(ShellWindow* source, ShellWindow* target, qint64 tabId, int insertIndex);
		void finishAutoMergeAnimation();
		void requestAbortOleDrag();
		void showDragDropSink(bool on);
		[[nodiscard]] bool isDragDropSink(QObject* watched) const;

		ShellApp* m_app = nullptr;
		TearOutPreview* m_tearOutPreview = nullptr;
		TabDragGhost* m_tabDragGhost = nullptr;
		SnapPreview* m_snapPreview = nullptr;
		/// Next tearOutTab() should create its shell maximized (released in a snap zone).
		bool m_tearOutMaximizePending = false;
		QWidget* m_dragDropSink = nullptr;
		QTimer* m_dragVisualTimer = nullptr;
		QPropertyAnimation* m_ghostSnapAnim = nullptr;
		QParallelAnimationGroup* m_autoMergeAnim = nullptr;
		ShellWindow* m_dragSource = nullptr;
		QPointer<ShellWindow> m_pendingMergeTarget;
		QPointer<ShellWindow> m_pendingMergeSource;
		QPointer<ShellWindow> m_previewTarget;
		qint64 m_dragTabId = 0;
		qint64 m_dragResumeTabId = 0;
		qint64 m_pendingMergeTabId = 0;
		int m_pendingMergeIndex = -1;
		QPoint m_dragHotSpot{40, 20};
		QPoint m_tabGhostHotSpot{20, 16};
		QPixmap m_tabDragFace;
		QSize m_dragPreviewSize{720, 480};
		int m_dragTabWidth = 0;
		bool m_dragDropHandled = false;
		bool m_dragActive = false;
		int m_oleTabDragDepth = 0;
		bool m_dragCancelled = false;
		bool m_dragAutoMerged = false;
		bool m_autoMergeAnimActive = false;
		bool m_finishAutoMergeGuard = false;
		bool m_tearOutDetached = false;
		bool m_dragMoveWholeShell = false;
		bool m_ghostSnapBackActive = false;
		bool m_dragForbiddenCursor = false;
		QRect m_dragSourceSavedGeometry;
		QPoint m_dragWindowHotSpot;
	};
} // namespace mps::host

#endif // __MPS_HOST_TAB_DRAG_CONTROLLER_H__