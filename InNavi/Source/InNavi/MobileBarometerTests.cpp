#if WITH_DEV_AUTOMATION_TESTS
#include "MobileLocationSource.h"
#include "MobileNavSource.h"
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
	FMobileBuilding Building;
	Building.FloorHeightMeters = 3.0;
	Building.Levels = {{-1, TEXT("B1")}, {1, TEXT("L1")}, {2, TEXT("L2")}};
	TestTrue(TEXT("A positive change estimates the next floor"), EstimateBarometricFloor(Building, 1, 3.1) == TOptional<int32>(2));
	TestTrue(TEXT("Basement is one step below level one"), EstimateBarometricFloor(Building, 1, -3.0) == TOptional<int32>(-1));
	TestFalse(TEXT("No estimate between floors"), EstimateBarometricFloor(Building, 1, 1.4).IsSet());
	TestFalse(TEXT("No estimate above the building"), EstimateBarometricFloor(Building, 2, 3.0).IsSet());
	return true;
}
#endif
