#ifndef __MPS_CLIENT_CONTENT_VIEW_H__
#define __MPS_CLIENT_CONTENT_VIEW_H__

#include "theme_scheme.hpp"

#include <QString>
#include <QWidget>

#include <functional>
#include <memory>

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
		/// Optional document open (Volition / product Clients). Default: unsupported.
		/// Deprecated (Phase 1b): openDocument is a product concept living on a
		/// framework type. Volition already opens through Invoke + its own
		/// OpenResult; do not add a saveDocument sibling. Do not call from new code.
		[[deprecated(
			"openDocument is a product concept on a framework type; drive opens through the Invoke channel")]] [[nodiscard]] virtual bool
		openDocument(const QString& /*path*/)
		{
			return false;
		}

		std::function<void()> onRequestNewContentView;
		std::function<void(mps::theme::Scheme)> onRequestTheme;
		/// Client → Host: update this ContentView's Host tab label (UTF-8 title in Invoke params).
		std::function<void(const QString& title)> onRequestTabTitle;
	};

	using ContentViewFactory = std::function<std::unique_ptr<ContentView>(qint64 tabId, const QString& title)>;
} // namespace mps::client

#endif // __MPS_CLIENT_CONTENT_VIEW_H__
