#ifndef __MPS_DEMO_CLIENT_THEME_SCHEME_MAP_H__
#define __MPS_DEMO_CLIENT_THEME_SCHEME_MAP_H__

#include "qtheme/types.hpp"
#include "theme_scheme.hpp"

namespace mps::demo
{
	/// Full four-value mapping shared by the appearance handler and the view's
	/// applyTheme (the two Engine writes must map identically).
	[[nodiscard]] inline qtheme::ColorScheme toQthemeColorScheme(mps::theme::Scheme scheme)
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
} // namespace mps::demo

#endif // __MPS_DEMO_CLIENT_THEME_SCHEME_MAP_H__
