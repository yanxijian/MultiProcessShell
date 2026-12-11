#ifndef __MPS_HOST_THEME_ORIGIN_H__
#define __MPS_HOST_THEME_ORIGIN_H__

namespace mps::host
{
	enum class ThemeOrigin
	{
		Startup,
		HostUi,
		ClientRequest,
		/// Host resolved ColorScheme::System to a concrete light/dark/hc via the
		/// current pack. Pushes the resolved value to Clients without re-applying or
		/// persisting it on the Host (the Host Engine stays in System).
		SystemResolved,
	};
} // namespace mps::host

#endif
