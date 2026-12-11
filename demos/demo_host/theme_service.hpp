#ifndef __MPS_DEMO_HOST_THEME_SERVICE_H__
#define __MPS_DEMO_HOST_THEME_SERVICE_H__

#include "qtheme/engine.hpp"
#include "qtheme/types.hpp"
#include "theme_origin.hpp"
#include "theme_scheme.hpp"

#include <QObject>

#include <memory>

class QApplication;

namespace mps::demo_host
{
	[[nodiscard]] inline qtheme::ColorScheme toColorScheme(mps::theme::Scheme scheme)
	{
		switch (scheme)
		{
		case mps::theme::Scheme::Dark:
			return qtheme::ColorScheme::Dark;
		case mps::theme::Scheme::HighContrast:
			return qtheme::ColorScheme::HighContrast;
		case mps::theme::Scheme::System:
			return qtheme::ColorScheme::System;
		case mps::theme::Scheme::Light:
		default:
			return qtheme::ColorScheme::Light;
		}
	}

	[[nodiscard]] inline mps::theme::Scheme toThemeScheme(qtheme::ColorScheme scheme)
	{
		switch (scheme)
		{
		case qtheme::ColorScheme::Dark:
			return mps::theme::Scheme::Dark;
		case qtheme::ColorScheme::HighContrast:
			return mps::theme::Scheme::HighContrast;
		case qtheme::ColorScheme::System:
			return mps::theme::Scheme::System;
		case qtheme::ColorScheme::Light:
		default:
			return mps::theme::Scheme::Light;
		}
	}

	/// Demo Host: owns QThemeEngine and persists Light/Dark. Wired to ShellApp::schemeChanged.
	class ThemeService final : public QObject
	{
		Q_OBJECT
	public:
		explicit ThemeService(QObject* parent = nullptr);

		void start(QApplication* app);
		[[nodiscard]] qtheme::Engine* engine() const
		{
			return m_engine.get();
		}
		[[nodiscard]] mps::theme::Scheme scheme() const;
		void applyScheme(mps::theme::Scheme scheme);
		[[nodiscard]] mps::theme::Scheme loadPersistedOrDefault() const;
		void persist(mps::theme::Scheme scheme) const;

	private:
		std::unique_ptr<qtheme::Engine> m_engine;
	};
} // namespace mps::demo_host

#endif
