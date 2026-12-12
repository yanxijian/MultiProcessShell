#include "mps_logging.hpp"

namespace mps::log
{
	const QLoggingCategory& ipc()
	{
		static const QLoggingCategory category("mps.ipc");
		return category;
	}

	const QLoggingCategory& session()
	{
		static const QLoggingCategory category("mps.session");
		return category;
	}

	const QLoggingCategory& embed()
	{
		static const QLoggingCategory category("mps.embed");
		return category;
	}
} // namespace mps::log
