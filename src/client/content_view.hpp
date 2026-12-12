#ifndef __MPS_CLIENT_CONTENT_VIEW_H__
#define __MPS_CLIENT_CONTENT_VIEW_H__

#include "theme_scheme.hpp"

#include <QString>
#include <QWidget>

#include <functional>
#include <memory>
#include <utility>

namespace mps::client
{
	/// Close decision returned by ContentView::queryClose() (Phase 1b).
	/// The framework never interprets WHY a view denies: "user cancelled" and
	/// "save failed" are both plain Deny — the product has already surfaced the
	/// reason before returning. There is deliberately no third state.
	enum class CloseDecision
	{
		Allow,
		Deny,
	};

	/// Abstract content surface owned by ClientApp (NOT a QWidget subclass — composition).
	class ContentView
	{
	public:
		virtual ~ContentView() = default;
		[[nodiscard]] virtual QWidget* widget() = 0;
		[[nodiscard]] virtual qint64 tabId() const = 0;
		virtual void realizeChrome()
		{
		}
		virtual void syncAfterEmbed()
		{
		}
		virtual void activate()
		{
		}
		virtual void applyTheme(mps::theme::Scheme)
		{
		}
		/// Close gate (Phase 1b): the Host asks before closing a tab. Default:
		/// Allow. The product may prompt / save here; returning Deny keeps the
		/// Host tab (the framework answers accept=false and closes nothing).
		/// Runs on the GUI thread inside envelope dispatch — keep it quick or
		/// defer the decision inside the product.
		[[nodiscard]] virtual CloseDecision queryClose()
		{
			return CloseDecision::Allow;
		}
		/// Framework-installed outgoing callbacks. ClientApp sets these once per
		/// view; the product subclass invokes the protected members below.
		/// Protected rather than public so only the framework can install them —
		/// a product can neither overwrite nor read its own wiring.
		void setOnRequestNewContentView(std::function<void()> handler)
		{
			onRequestNewContentView = std::move(handler);
		}
		void setOnRequestTheme(std::function<void(mps::theme::Scheme)> handler)
		{
			onRequestTheme = std::move(handler);
		}
		void setOnRequestTabTitle(std::function<void(const QString& title)> handler)
		{
			onRequestTabTitle = std::move(handler);
		}

	protected:
		std::function<void()> onRequestNewContentView;
		std::function<void(mps::theme::Scheme)> onRequestTheme;
		/// Client → Host: update this ContentView's Host tab label (UTF-8 title in Invoke params).
		std::function<void(const QString& title)> onRequestTabTitle;
	};

	using ContentViewFactory = std::function<std::unique_ptr<ContentView>(qint64 tabId, const QString& title)>;
} // namespace mps::client

#endif // __MPS_CLIENT_CONTENT_VIEW_H__
