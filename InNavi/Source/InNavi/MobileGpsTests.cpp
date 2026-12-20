#if WITH_DEV_AUTOMATION_TESTS

#include "GeoProjection.h"
#include "MobileAppWidget.h"
#include "MobileMapWidget.h"
#include "MobileMockSource.h"
#include "MobileRealSource.h"

#include "Components/Button.h"
#include "Engine/World.h"
#include "Misc/AutomationTest.h"
#include "Misc/ScopeExit.h"
#include "Misc/Paths.h"

namespace
{
	class FFakeMobileLocationSource final : public IMobileLocationSource
	{
	public:
		TOptional<FVector2D> ReadLocation() override
		{
			++ReadCount;
			return Fix;
		}

		TOptional<FVector2D> Fix;
		int32 ReadCount = 0;
		TSharedPtr<bool> Destroyed;
		~FFakeMobileLocationSource() override { if (Destroyed) *Destroyed = true; }
	};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMobileGpsTest, "InNavi.Mobile.Gps",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMobileGpsTest::RunTest(const FString& Parameters)
{
	const auto Data = MakeShared<FMobileRealSource>(FPaths::ProjectDir() / TEXT("Data/map_extended.db"));
	const auto Sites = Data->ListSites();
	if (!TestTrue(TEXT("The bundled campus database loads"), !Sites.IsEmpty())) return false;
	const auto Origin = Data->GetGeoOrigin(Sites[0].Id);
	if (!TestTrue(TEXT("The database exposes its projection origin"), Origin.IsSet())) return false;

	UWorld* World = UWorld::CreateWorld(EWorldType::Game, false);
	if (!TestNotNull(TEXT("The test world is created"), World)) return false;
	ON_SCOPE_EXIT { World->DestroyWorld(false); };

	auto* App = CreateWidget<UMobileAppWidget>(World, UMobileAppWidget::StaticClass());
	if (!TestNotNull(TEXT("The app is created"), App)) return false;
	App->SetSource(Data, Sites[0].Id);
	const TSharedRef<SWidget> Widget = App->TakeWidget();
	auto* Map = App->GetMapView();
	if (!TestNotNull(TEXT("The app has a map"), Map)) return false;
	Map->SetViewSize(375.0, 812.0);

	auto Fake = MakeUnique<FFakeMobileLocationSource>();
	auto* Location = Fake.Get();
	App->SetLocationSource(MoveTemp(Fake));
	App->UpdateLocation(0.f);
	TestFalse(TEXT("No fix means no GPS dot"), Map->GetGpsPosition().IsSet());

	Location->Fix = FVector2D(Origin->X + 20.0 / GeoProjection::MetersPerDegreeLat,
		Origin->Y + 35.0 / GeoProjection::MetersPerDegreeLon(Origin->X));
	App->UpdateLocation(0.5f);
	TestEqual(TEXT("The source is not polled each frame"), Location->ReadCount, 1);
	App->UpdateLocation(0.5f);
	const auto Position = Map->GetGpsPosition();
	if (!TestTrue(TEXT("The first fix reaches the dot"), Position.IsSet())) return false;
	TestTrue(TEXT("The dot is in campus meters, north then east"), Position->Equals(FVector2D(20.0, 35.0), 1.e-6));

	auto* Locate = Cast<UButton>(App->FindNamedWidget(TEXT("Btn_Locate")));
	if (!TestNotNull(TEXT("The app has a Locate button"), Locate)) return false;
	Locate->OnClicked.Broadcast();
	TestTrue(TEXT("Locate switches to campus overview"), Map->IsOverview());
	const FVector2D PanAfterLocate = Map->GetPan();
	TestTrue(TEXT("Locate centers the campus view on the fix"), !PanAfterLocate.IsNearlyZero());

	Location->Fix = *Origin;
	App->UpdateLocation(1.f);
	TestTrue(TEXT("A new fix moves the dot without panning the map"),
		Map->GetGpsPosition().IsSet() && Map->GetGpsPosition()->IsNearlyZero() && Map->GetPan().Equals(PanAfterLocate));

	Location->Fix = FVector2D(91.0, 0.0);
	App->UpdateLocation(1.f);
	TestTrue(TEXT("An invalid fix leaves the last valid dot in place"),
		Map->GetGpsPosition().IsSet() && Map->GetGpsPosition()->IsNearlyZero());
	App->UpdateLocation(10.f);
	TestFalse(TEXT("prolonged loss expires the old fix"), Map->GetGpsPosition().IsSet());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMobileGpsSwitchTest, "InNavi.Mobile.GpsSiteSwitch",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMobileGpsSwitchTest::RunTest(const FString& Parameters)
{
	struct FSites : FMobileMockSource
	{
		FString MappedSite;
		TOptional<FVector2D> GetGeoOrigin(const FString& Id) override
		{
			if (Id == MappedSite) return FVector2D(1.4, 103.9);
			return {};
		}
	};
	auto Data = MakeShared<FSites>();
	const auto Sites = Data->ListSites();
	if (!TestTrue(TEXT("two sites available"), Sites.Num() >= 2)) return false;
	Data->MappedSite = Sites[0].Id;
	auto* World = UWorld::CreateWorld(EWorldType::Game, false);
	ON_SCOPE_EXIT { World->DestroyWorld(false); };
	auto* App = CreateWidget<UMobileAppWidget>(World, UMobileAppWidget::StaticClass());
	App->SetSource(Data, Sites[0].Id);
	const auto Widget = App->TakeWidget();
	auto Fake = MakeUnique<FFakeMobileLocationSource>();
	auto Released = MakeShared<bool>(false);
	Fake->Destroyed = Released;
	Fake->Fix = Data->GetGeoOrigin(Sites[0].Id);
	App->SetLocationSource(MoveTemp(Fake));
	App->UpdateLocation(0.f);
	TestTrue(TEXT("georeferenced site shows a fix"), App->GetMapView()->GetGpsPosition().IsSet());
	App->OpenSite(Sites[1].Id);
	TestTrue(TEXT("leaving releases the GPS and heading source"), *Released);
	TestFalse(TEXT("the next site has no old GPS dot"), App->GetMapView()->GetGpsPosition().IsSet());
	return true;
}

#endif
