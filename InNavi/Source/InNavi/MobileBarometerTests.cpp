#if WITH_DEV_AUTOMATION_TESTS
#include "MobileLocationSource.h"
#include "Misc/AutomationTest.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMobileBarometerTest, "InNavi.Mobile.Barometer",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMobileBarometerTest::RunTest(const FString& Parameters)
{
	const auto SameFloor = BarometricHeightChange(1013.25, 1013.25);
	const auto Up = BarometricHeightChange(1013.25, 1012.85);
	const auto Down = BarometricHeightChange(1012.85, 1013.25);
	TestTrue(TEXT("Same pressure means zero change"), SameFloor && FMath::IsNearlyZero(*SameFloor));
	TestTrue(TEXT("Falling pressure estimates an ascent"), Up && FMath::IsNearlyEqual(*Up, 3.33, 0.1));
	TestTrue(TEXT("Rising pressure estimates a descent"), Up && Down && FMath::IsNearlyEqual(*Down, -*Up));
	TestFalse(TEXT("No pressure sample has no height estimate"), BarometricHeightChange(1013.25, 0.0).IsSet());
	return true;
}
#endif
