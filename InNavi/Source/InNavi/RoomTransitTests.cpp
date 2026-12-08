#if WITH_DEV_AUTOMATION_TESTS

#include "UiTestFixture.h"
#include "RoomTransit.h"
#include "InteriorRoom.h"
#include "InteriorScreenWidget.h"
#include "NavigationRoutePlanner.h"
#include "PolyBuilding.h"
#include "LayoutValidation.h"
#include "FloorLayout.h"
#include "Components/Button.h"
#include "Components/ComboBoxString.h"
#include "Misc/AutomationTest.h"
#include "Misc/ScopeExit.h"

namespace InNaviTransitTests
{
	void Prepare(FNavigationSearchFixture& F)
	{
		F.Interior->ClearLoadedInterior(); F.Generator->ClearAllBuildings();
		F.Generator->SpawnBuildingFromData(TEXT("TRANSIT"), TEXT("Transit"), {{0,0},{1600,0},{1600,1000},{0,1000}}, 1, 300, {});
		F.Interior->LoadInteriorForBuilding(TEXT("TRANSIT"));
	}
	AInteriorRoom* Room(FNavigationSearchFixture& F, const FString& Id, double Left, double Right, double Bottom, double Top)
	{
		FString Error;
		auto* R = F.Interior->CreateRoomFromFootprint({{Left,Bottom},{Right,Bottom},{Right,Top},{Left,Top}}, Id, Id, true, false, false, Error);
		if (!R) return nullptr;
		R->RoomType = TEXT("Classroom");
		FInteriorOpening Door; Door.Id = Id + TEXT("L"); Door.EdgeIndex = 3; Door.Offset = (Top - Bottom) / 2 - 45; Door.Width = 90;
		R->AddOpening(Door); Door.Id = Id + TEXT("R"); Door.EdgeIndex = 1; R->AddOpening(Door);
		return R;
	}
	FNavigationRoutePoint Point(FVector2D P)
	{
		FNavigationRoutePoint R; R.BuildingId = TEXT("TRANSIT"); R.Position = P; return R;
	}
	double Length(const FNavigationRouteResult& Route)
	{
		double Result = 0; for (int32 I = 1; I < Route.Points.Num(); ++I) Result += FVector2D::Distance(Route.Points[I-1].Position, Route.Points[I].Position); return Result;
	}
	bool UsesClassroom(const FNavigationRouteResult& Route)
	{
		// Independent rectangle clipping, including segments that skip over the whole room.
		for (int32 I = 1; I < Route.Points.Num(); ++I)
		{
			const FVector2D A = Route.Points[I-1].Position, D = Route.Points[I].Position - A;
			double Lo = 0, Hi = 1;
			for (int32 Axis = 0; Axis < 2; ++Axis)
			{
				const double Min = Axis ? 300.01 : 500.01, Max = Axis ? 699.99 : 999.99;
				if (FMath::Abs(D[Axis]) < 1e-9) { if (A[Axis] < Min || A[Axis] > Max) Hi = -1; }
				else { const double T = (Min-A[Axis])/D[Axis], U = (Max-A[Axis])/D[Axis]; Lo = FMath::Max(Lo,FMath::Min(T,U)); Hi = FMath::Min(Hi,FMath::Max(T,U)); }
			}
			if (Hi > Lo + 1e-6) return true;
		}
		return false;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRoomTransitRouting, "InNavi.Navigation.RoomTransit.Routing", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRoomTransitRouting::RunTest(const FString& Parameters)
{
	using namespace InNaviTransitTests;
	const auto Original = FNavigationRoutePlanner::GetBackend();
	ON_SCOPE_EXIT { FNavigationRoutePlanner::SetBackend(Original); FNavigationRoutePlanner::SetGraphFiles({},{}); FNavigationRoutePlanner::ClearGraphCache(); };
	for (auto Backend : {ENavigationRouteBackend::Dijkstra, ENavigationRouteBackend::NavMesh})
	{
		FNavigationRoutePlanner::SetBackend(Backend); FNavigationRoutePlanner::SetGraphFiles({},{}); FNavigationRoutePlanner::ClearGraphCache();
		FNavigationSearchFixture F; Prepare(F); auto* R = Room(F, TEXT("CLASS"),500,1000,300,700);
		if (!TestNotNull(TEXT("two-door classroom"),R)) return false;
		const auto Start = Point({250,500}), End = Point({1250,500}), InsideRoom = Point({750,500});
		FNavigationRouteResult Route;
		auto Find = [&] { return FNavigationRoutePlanner::FindCampusRoute(*F.Generator,*F.Interior,Start,End,Route); };
		TestTrue(TEXT("default classroom has an alternative route"),Find());
		TestFalse(TEXT("public two-door classroom is not a passageway by default"),UsesClassroom(Route));
		const double Detour = Length(Route);
		for (bool Leaving : {false,true}) TestTrue(TEXT("endpoint-only room remains a valid start and destination"),FNavigationRoutePlanner::FindCampusRoute(*F.Generator,*F.Interior,Leaving ? InsideRoom : Start,Leaving ? End : InsideRoom,Route));
		F.Interior->SetRoomTransitPolicy(R->RoomId,ERoomTransitPolicy::Allow);
		TestTrue(TEXT("explicit allow route exists"),Find()); TestTrue(TEXT("explicit allow enables the shortcut"),UsesClassroom(Route));
		TestTrue(TEXT("allowed shortcut is shorter than the detour"),Length(Route) < Detour - 50);
		F.Interior->SetRoomTransitPolicy(R->RoomId,ERoomTransitPolicy::EndpointOnly);
		TestTrue(TEXT("cache reflects transit edit"),Find()); TestFalse(TEXT("cached allowed path is not reused after denial"),UsesClassroom(Route));
		for (const FString Type : {TEXT("Corridor"),TEXT("Lift lobby"),TEXT("Study area")})
		{
			F.Interior->SetRoomType(R->RoomId,Type); F.Interior->SetRoomTransitPolicy(R->RoomId,ERoomTransitPolicy::Automatic);
			TestTrue(Type + TEXT(" route exists"),Find()); TestTrue(Type + TEXT(" permits automatic transit"),UsesClassroom(Route));
			F.Interior->SetRoomTransitPolicy(R->RoomId,ERoomTransitPolicy::EndpointOnly);
			TestTrue(TEXT("explicit deny route exists"),Find()); TestFalse(TEXT("explicit deny overrides circulation type"),UsesClassroom(Route));
		}
		F.Interior->SetRoomTransitPolicy(R->RoomId,ERoomTransitPolicy::Allow);
		for (bool KeyOnly : {false,true})
		{
			R->bIsPublic = KeyOnly; R->bRequiresKey = KeyOnly; FNavigationRoutePlanner::ClearGraphCache();
			TestTrue(TEXT("restricted room can be bypassed"),Find()); TestFalse(TEXT("transit permission cannot override private/key access"),UsesClassroom(Route));
			TestFalse(TEXT("transit permission cannot admit a restricted endpoint"),FNavigationRoutePlanner::FindCampusRoute(*F.Generator,*F.Interior,Start,InsideRoom,Route));
		}
		R->bIsPublic = true; R->bRequiresKey = false;
		FNavigationRouteJob Pending(*F.Generator,*F.Interior,Start,End);
		F.Interior->SetRoomTransitPolicy(R->RoomId,ERoomTransitPolicy::EndpointOnly);
		while (!Pending.Step(.01)) {}
		TestFalse(TEXT("editing transit cancels an in-flight route"),Pending.Succeeded());
		for (bool Allowed : {false,true})
		{
			F.Interior->SetRoomTransitPolicy(TEXT("CLASS"),Allowed ? ERoomTransitPolicy::Allow : ERoomTransitPolicy::EndpointOnly);
			F.Interior->SyncInteriorToBuildingGenerator(); F.Interior->ClearLoadedInterior(); FNavigationRoutePlanner::ClearGraphCache();
			TestTrue(TEXT("unloaded building route reads stored JSON"),Find());
			TestEqual(TEXT("stored JSON transit permission matches live permission"),UsesClassroom(Route),Allowed);
			F.Interior->LoadInteriorForBuilding(TEXT("TRANSIT"));
		}
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRoomTransitValidation, "InNavi.Navigation.RoomTransit.Validation", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRoomTransitValidation::RunTest(const FString& Parameters)
{
	using namespace InNaviTransitTests;
	const auto Original = FNavigationRoutePlanner::GetBackend();
	ON_SCOPE_EXIT { FNavigationRoutePlanner::SetBackend(Original); FNavigationRoutePlanner::SetGraphFiles({},{}); FNavigationRoutePlanner::ClearGraphCache(); };
	for (auto Backend : {ENavigationRouteBackend::Dijkstra, ENavigationRouteBackend::NavMesh})
	{
		FNavigationRoutePlanner::SetBackend(Backend); FNavigationRoutePlanner::SetGraphFiles({},{}); FNavigationRoutePlanner::ClearGraphCache();
		FNavigationSearchFixture F; Prepare(F); FString Error;
		if (!TestNotNull(TEXT("full-width room barrier"),Room(F,TEXT("BRIDGE"),500,1000,0,1000)) || !TestNotNull(TEXT("room beyond barrier"),Room(F,TEXT("TARGET"),1150,1450,300,700))) return false;
		TestFalse(TEXT("entrance exists"),F.Interior->AddEntranceAtPoint({0,500},240,Error).IsEmpty());
		for (bool Allowed : {false,true})
		{
			F.Interior->SetRoomTransitPolicy(TEXT("BRIDGE"),Allowed ? ERoomTransitPolicy::Allow : ERoomTransitPolicy::EndpointOnly);
			FNavigationRouteResult Route;
			TestEqual(TEXT("route respects bridge permission"),FNavigationRoutePlanner::FindCampusRoute(*F.Generator,*F.Interior,Point({250,500}),Point({1300,500}),Route),Allowed);
			LayoutValidation::FReport Report; FNavigationRoutePlanner::ValidateLayoutConnectivity(*F.Generator,*F.Interior,TEXT("TRANSIT"),Report);
			const bool Unreachable = Report.Issues.ContainsByPredicate([](const auto& Issue) { return Issue.Rule == TEXT("ROOM_UNREACHABLE") && Issue.ObjectId == TEXT("TARGET"); });
			TestEqual(TEXT("validation destination probes do not bridge endpoint-only rooms"),Unreachable,!Allowed);
			TestFalse(TEXT("bridge itself can still be a destination"),Report.Issues.ContainsByPredicate([](const auto& Issue) { return Issue.Rule == TEXT("ROOM_UNREACHABLE") && Issue.ObjectId == TEXT("BRIDGE"); }));
		}
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRoomTransitAuthoring, "InNavi.Navigation.RoomTransit.Authoring", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRoomTransitAuthoring::RunTest(const FString& Parameters)
{
	using namespace InNaviTransitTests;
	FNavigationSearchFixture F; Prepare(F); if (!TestNotNull(TEXT("room"),Room(F,TEXT("CLASS"),500,1000,300,700))) return false;
	F.Interior->SetRoomTags(TEXT("CLASS"),{TEXT("manual")}); F.Interior->RecordHistorySnapshot();
	auto* PC = F.MakeController(); PC->ToggleSelectMode();
	auto* Screen = NewObject<UInteriorScreenWidget>(); Screen->Initialize(); Screen->TakeWidget(); Screen->SetOwningPlayer(PC);
	FScriptDelegate Selected; Selected.BindUFunction(Screen,TEXT("HandleSelectedRoomChanged")); PC->OnSelectedRoomChanged.AddUnique(Selected); PC->SelectRoom(TEXT("CLASS"));
	auto* Combo = Cast<UComboBoxString>(Screen->FindScreenWidget(TEXT("Cmb_RoomTransit"))); auto* Save = Cast<UButton>(Screen->FindScreenWidget(TEXT("Btn_ApplyRoom")));
	if (!TestNotNull(TEXT("transit dropdown"),Combo) || !TestNotNull(TEXT("save"),Save)) return false;
	Combo->SetSelectedOption(RoomTransit::Label(ERoomTransitPolicy::Allow)); Save->OnClicked.Broadcast();
	TestTrue(TEXT("editor applies separate transit permission"),F.Interior->GetRoomTransitPolicy(TEXT("CLASS")) == ERoomTransitPolicy::Allow);
	TestTrue(TEXT("undo restores automatic"),F.Interior->Undo() && F.Interior->GetRoomTransitPolicy(TEXT("CLASS")) == ERoomTransitPolicy::Automatic);
	TestTrue(TEXT("redo restores allow"),F.Interior->Redo() && F.Interior->GetRoomTransitPolicy(TEXT("CLASS")) == ERoomTransitPolicy::Allow);
	F.Interior->SyncInteriorToBuildingGenerator(); F.Interior->LoadInteriorForBuilding(TEXT("TRANSIT"));
	TestTrue(TEXT("saved reload preserves allow"),F.Interior->GetRoomTransitPolicy(TEXT("CLASS")) == ERoomTransitPolicy::Allow);
	F.Interior->SetRoomTransitPolicy(TEXT("CLASS"),ERoomTransitPolicy::EndpointOnly); F.Interior->SyncInteriorToBuildingGenerator(); F.Interior->LoadInteriorForBuilding(TEXT("TRANSIT"));
	TestTrue(TEXT("saved reload preserves explicit deny"),F.Interior->GetRoomTransitPolicy(TEXT("CLASS")) == ERoomTransitPolicy::EndpointOnly);
	F.Interior->AddFloor(); FString Error; auto* Copy = F.Interior->DuplicateRoomToFloor(TEXT("CLASS"),2,Error);
	TestNotNull(TEXT("duplicate to another floor"),Copy); if (Copy) TestTrue(TEXT("duplicate retains transit permission"),Copy->TransitPolicy == ERoomTransitPolicy::EndpointOnly);
	auto Malformed = MakeShared<FJsonObject>(); Malformed->SetStringField(TEXT("allowTransit"),TEXT("true"));
	TestTrue(TEXT("malformed override fails closed"),RoomTransit::Read(Malformed) == ERoomTransitPolicy::EndpointOnly);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRoomTransitConcave, "InNavi.Navigation.RoomTransit.Concave", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRoomTransitConcave::RunTest(const FString& Parameters)
{
	using namespace InNaviTransitTests;
	const auto Original = FNavigationRoutePlanner::GetBackend();
	ON_SCOPE_EXIT { FNavigationRoutePlanner::SetBackend(Original); FNavigationRoutePlanner::SetGraphFiles({},{}); FNavigationRoutePlanner::ClearGraphCache(); };
	for (auto Backend : {ENavigationRouteBackend::Dijkstra, ENavigationRouteBackend::NavMesh})
	{
		FNavigationRoutePlanner::SetBackend(Backend); FNavigationRoutePlanner::SetGraphFiles({},{}); FNavigationRoutePlanner::ClearGraphCache();
		FNavigationSearchFixture F; Prepare(F); FString Error;
		auto* R = F.Interior->CreateRoomFromFootprint({{400,200},{1200,200},{1200,800},{1000,800},{1000,400},{600,400},{600,800},{400,800}},TEXT("CONCAVE"),TEXT("Concave"),true,false,false,Error);
		if (!TestNotNull(TEXT("concave endpoint-only room"),R)) return false;
		FNavigationRouteResult Route;
		TestTrue(TEXT("same concave room routes around its notch"),FNavigationRoutePlanner::FindCampusRoute(*F.Generator,*F.Interior,Point({500,650}),Point({1100,650}),Route));
		TestTrue(TEXT("concave route needs turns"),Route.Points.Num() > 2);
		for (int32 I = 1; I < Route.Points.Num(); ++I) for (int32 Sample = 0; Sample <= 100; ++Sample)
		{
			const auto P = FMath::Lerp(Route.Points[I-1].Position,Route.Points[I].Position,Sample / 100.0);
			if (P.X > 600 && P.X < 1000) TestTrue(TEXT("concave route avoids notch and its walls"),P.Y <= 370.05);
		}
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRoomTransitGeneratedDoorways, "InNavi.Navigation.RoomTransit.GeneratedDoorways", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRoomTransitGeneratedDoorways::RunTest(const FString& Parameters)
{
	const auto Original = FNavigationRoutePlanner::GetBackend();
	ON_SCOPE_EXIT { FNavigationRoutePlanner::SetBackend(Original); FNavigationRoutePlanner::SetGraphFiles({},{}); FNavigationRoutePlanner::ClearGraphCache(); };
	for (int32 Seed : {1,3})
	{
		FNavigationSearchFixture F; F.Interior->ClearLoadedInterior();
		auto* Building = F.Generator->SpawnBuildingFromData(TEXT("R-Wedge"),TEXT("R-Wedge"),{{0,0},{600,120},{580,260},{20,160}},1,400,{19000,9000});
		F.Interior->LoadInteriorForBuilding(TEXT("R-Wedge")); FFloorGenerationResult Result;
		if (!TestTrue(TEXT("angled layout generates"),F.Interior->GenerateFloor(Seed,Result))) return false;
		const auto& Rooms = F.Interior->GetRoomsOnFloor(1);
		auto Centre = [](const auto& Polygon) { FVector2D Sum(0,0); for (auto P : Polygon) Sum += P; return Sum / Polygon.Num(); };
		for (auto Backend : {ENavigationRouteBackend::Dijkstra, ENavigationRouteBackend::NavMesh})
		{
			FNavigationRoutePlanner::SetBackend(Backend); FNavigationRoutePlanner::SetGraphFiles({},{}); FNavigationRoutePlanner::ClearGraphCache();
			for (int32 I = 1; I < Rooms.Num(); ++I)
			{
				FNavigationRouteResult Route;
				TestTrue(FString::Printf(TEXT("backend %d wedge seed %d: %s to %s"),static_cast<int32>(Backend),Seed,*Rooms[0]->RoomName,*Rooms[I]->RoomName),FNavigationRoutePlanner::FindRoute(*Building,*F.Interior,F.Generator->GetScale(),1,Centre(Rooms[0]->GetFootprint()),1,Centre(Rooms[I]->GetFootprint()),Route));
			}
		}
	}
	return true;
}

#endif
