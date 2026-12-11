// Phase B3: theme wire protocol accepts light/dark/hc/system (case-insensitive,
// trimmed) and rejects unknown values without downgrading to Light. No QProcess.
#include "theme_scheme.hpp"

#include <gtest/gtest.h>

TEST(ThemeSchemeWire, FromParamsAcceptsFourValues)
{
	mps::theme::Scheme scheme = mps::theme::Scheme::Light;
	EXPECT_TRUE(mps::theme::fromParams("light", &scheme));
	EXPECT_EQ(scheme, mps::theme::Scheme::Light);
	EXPECT_TRUE(mps::theme::fromParams("dark", &scheme));
	EXPECT_EQ(scheme, mps::theme::Scheme::Dark);
	EXPECT_TRUE(mps::theme::fromParams("hc", &scheme));
	EXPECT_EQ(scheme, mps::theme::Scheme::HighContrast);
	EXPECT_TRUE(mps::theme::fromParams("system", &scheme));
	EXPECT_EQ(scheme, mps::theme::Scheme::System);
}

TEST(ThemeSchemeWire, FromParamsIsCaseInsensitiveAndTrimmed)
{
	mps::theme::Scheme scheme = mps::theme::Scheme::Light;
	EXPECT_TRUE(mps::theme::fromParams("LIGHT", &scheme));
	EXPECT_EQ(scheme, mps::theme::Scheme::Light);
	EXPECT_TRUE(mps::theme::fromParams("  HC  ", &scheme));
	EXPECT_EQ(scheme, mps::theme::Scheme::HighContrast);
	EXPECT_TRUE(mps::theme::fromParams("System", &scheme));
	EXPECT_EQ(scheme, mps::theme::Scheme::System);
}

TEST(ThemeSchemeWire, FromParamsRejectsUnknownWithoutDowngrade)
{
	mps::theme::Scheme scheme = mps::theme::Scheme::Dark;
	EXPECT_FALSE(mps::theme::fromParams("", &scheme));
	EXPECT_FALSE(mps::theme::fromParams("sepia", &scheme));
	EXPECT_FALSE(mps::theme::fromParams("highcontrast", &scheme));
	EXPECT_FALSE(mps::theme::fromParams("light dark", &scheme));
	// Rejection must not silently rewrite the out value to Light.
	EXPECT_EQ(scheme, mps::theme::Scheme::Dark);
	EXPECT_FALSE(mps::theme::fromParams("hc", nullptr));
}

TEST(ThemeSchemeWire, ToParamsRoundTripsLegacyBytes)
{
	EXPECT_EQ(mps::theme::toParams(mps::theme::Scheme::Light), QByteArrayLiteral("light"));
	EXPECT_EQ(mps::theme::toParams(mps::theme::Scheme::Dark), QByteArrayLiteral("dark"));
	EXPECT_EQ(mps::theme::toParams(mps::theme::Scheme::HighContrast), QByteArrayLiteral("hc"));
	EXPECT_EQ(mps::theme::toParams(mps::theme::Scheme::System), QByteArrayLiteral("system"));
}
