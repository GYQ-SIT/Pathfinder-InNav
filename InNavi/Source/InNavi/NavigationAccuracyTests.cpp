#if WITH_DEV_AUTOMATION_TESTS

#include "UiTestFixture.h"
#include "InteriorRoom.h"
#include "PolyBuilding.h"
#include "LayoutValidation.h"
#include "Dom/JsonObject.h"
#include "Misc/AutomationTest.h"
#include "Misc/FileHelper.h"
#include "Misc/ScopeExit.h"
#include "HAL/FileManager.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"

DEFINE_LOG_CATEGORY_STATIC(LogRouteAccuracy, Log, All);

// Independent test oracle: reads authored polygons/openings and intersects complete route
// segments analytically. It does not call the planner's visibility, wall or mesh predicates.
namespace InNaviAccuracy
{
	struct FGap { int32 Edge; double Begin, End; bool bWalkable; };
	struct FRoom
	{
		FString Id, Name, Type;
		TArray<FVector2D> Polygon;
		TArray<FGap> Gaps;
		bool bClosed = true, bRestricted = false, bAllowTransit = false;
	};
	struct FWall { FVector2D A, B; };
	struct FFloor { double Thickness = 20; TArray<FRoom> Rooms; TArray<FWall> Walls; };
	struct FBuilding { FVector2D Offset = FVector2D::ZeroVector; TArray<FVector2D> Polygon; TMap<int32, FFloor> Floors; };
	struct FMap { double Scale = 1; TMap<FString, FBuilding> Buildings; };
	struct FEndpoint { FNavigationRoutePoint Point; FString Label; };
	struct FQuery { int32 From, To; FString Kind; FNavigationRoutePreferences Preferences; };

	double Cross(FVector2D A, FVector2D B) { return A.X * B.Y - A.Y * B.X; }
	double PointDistance(FVector2D P, FVector2D A, FVector2D B)
	{
		const auto D = B - A;
		const double T = D.SizeSquared() > 0 ? FMath::Clamp(FVector2D::DotProduct(P - A, D) / D.SizeSquared(), 0.0, 1.0) : 0;
		return FVector2D::Distance(P, A + T * D);
	}
	bool Inside(FVector2D P, const TArray<FVector2D>& Polygon)
	{
		bool Result = false;
		for (int32 I = 0, J = Polygon.Num() - 1; I < Polygon.Num(); J = I++)
		{
			const auto A = Polygon[J], B = Polygon[I];
			if (PointDistance(P, A, B) < 1e-8) return false; // Strict interior; touching is not traversing.
			if ((A.Y > P.Y) != (B.Y > P.Y) && P.X < A.X + (P.Y - A.Y) * (B.X - A.X) / (B.Y - A.Y)) Result = !Result;
		}
		return Result;
	}
	bool Intersection(FVector2D A, FVector2D B, FVector2D C, FVector2D D, double& T)
	{
		const double Denom = Cross(B - A, D - C);
		if (FMath::Abs(Denom) < 1e-12) return false;
		T = Cross(C - A, D - C) / Denom;
		const double U = Cross(C - A, B - A) / Denom;
		return T >= -1e-9 && T <= 1 + 1e-9 && U >= -1e-9 && U <= 1 + 1e-9;
	}
	double SegmentDistance(FVector2D A, FVector2D B, FVector2D C, FVector2D D)
	{
		double T;
		if (Intersection(A, B, C, D, T)) return 0;
		return FMath::Min(FMath::Min(PointDistance(A, C, D), PointDistance(B, C, D)),
			FMath::Min(PointDistance(C, A, B), PointDistance(D, A, B)));
	}
	double InteriorLength(FVector2D A, FVector2D B, const TArray<FVector2D>& Polygon)
	{
		TArray<double> Cuts { 0, 1 };
		for (int32 I = 0; I < Polygon.Num(); ++I)
		{
			double T;
			if (Intersection(A, B, Polygon[I], Polygon[(I + 1) % Polygon.Num()], T)) Cuts.Add(FMath::Clamp(T, 0.0, 1.0));
		}
		Cuts.Sort(); double Fraction = 0;
		for (int32 I = 1; I < Cuts.Num(); ++I)
			if (Inside(A + (B - A) * ((Cuts[I - 1] + Cuts[I]) / 2), Polygon)) Fraction += Cuts[I] - Cuts[I - 1];
		return Fraction * FVector2D::Distance(A, B);
	}
	void MakeWalls(FFloor& Floor, double Scale)
	{
		Floor.Walls.Reset();
		for (const auto& Room : Floor.Rooms)
			for (int32 E = 0; E < Room.Polygon.Num() - (Room.bClosed ? 0 : 1); ++E)
			{
				const auto A = Room.Polygon[E], B = Room.Polygon[(E + 1) % Room.Polygon.Num()];
				const double Length = FVector2D::Distance(A, B); if (Length < 1e-8) continue;
				TArray<double> Cuts { 0, Length };
				for (const auto& Gap : Room.Gaps) if (Gap.Edge == E && Gap.bWalkable && !Room.bRestricted)
				{ Cuts.Add(FMath::Clamp(Gap.Begin / Scale, 0.0, Length)); Cuts.Add(FMath::Clamp(Gap.End / Scale, 0.0, Length)); }
				Cuts.Sort();
				for (int32 I = 1; I < Cuts.Num(); ++I)
				{
					if (Cuts[I] - Cuts[I - 1] < 1e-8) continue;
					const double Mid = (Cuts[I] + Cuts[I - 1]) / 2;
					const bool bGap = !Room.bRestricted && Room.Gaps.ContainsByPredicate([&](const auto& G)
					{ return G.Edge == E && G.bWalkable && Mid > G.Begin / Scale && Mid < G.End / Scale; });
					if (!bGap) Floor.Walls.Add({ A + (B - A) * (Cuts[I - 1] / Length), A + (B - A) * (Cuts[I] / Length) });
				}
			}
	}
	FVector2D XY(const TSharedPtr<FJsonValue>& Value)
	{
		const auto& V = Value->AsArray(); return { V[0]->AsNumber(), V[1]->AsNumber() };
	}
	FMap Read(const TSharedPtr<FJsonObject>& Root)
	{
		FMap Result; Root->TryGetNumberField(TEXT("scale"), Result.Scale);
		for (const auto& Value : Root->GetArrayField(TEXT("buildings")))
		{
			const auto Object = Value->AsObject(); FBuilding Building;
			Building.Offset = XY(Object->GetField<EJson::Array>(TEXT("offset")));
			for (const auto& P : Object->GetArrayField(TEXT("footprint"))) Building.Polygon.Add(XY(P));
			const TSharedPtr<FJsonObject>* Interior = nullptr;
			if (Object->TryGetObjectField(TEXT("interior"), Interior))
				for (const auto& FloorValue : (*Interior)->GetArrayField(TEXT("floors")))
				{
					const auto Data = FloorValue->AsObject(); FFloor Floor;
					Data->TryGetNumberField(TEXT("wallThickness"), Floor.Thickness);
					for (const auto& RoomValue : Data->GetArrayField(TEXT("rooms")))
					{
						const auto R = RoomValue->AsObject(); FRoom Room;
						Room.Id = R->GetStringField(TEXT("id")); R->TryGetStringField(TEXT("name"), Room.Name);
						Room.Type = TEXT("Other"); R->TryGetStringField(TEXT("roomType"), Room.Type); R->TryGetBoolField(TEXT("closed"), Room.bClosed);
						FString Access; bool Key = false; R->TryGetStringField(TEXT("access"), Access); R->TryGetBoolField(TEXT("requireKey"), Key);
						Room.bRestricted = Access.Equals(TEXT("private"), ESearchCase::IgnoreCase) || Key;
						Room.bAllowTransit = Room.Type.Equals(TEXT("Corridor"), ESearchCase::IgnoreCase) || Room.Type.Equals(TEXT("Lift lobby"), ESearchCase::IgnoreCase) || Room.Type.Equals(TEXT("Study area"), ESearchCase::IgnoreCase);
						if (R->HasField(TEXT("allowTransit"))) { bool Allow = false; Room.bAllowTransit = R->HasTypedField<EJson::Boolean>(TEXT("allowTransit")) && R->TryGetBoolField(TEXT("allowTransit"), Allow) && Allow; }
						for (const auto& P : R->GetArrayField(TEXT("footprint"))) Room.Polygon.Add(XY(P));
						const TArray<TSharedPtr<FJsonValue>>* Openings = nullptr;
						if (R->TryGetArrayField(TEXT("openings"), Openings)) for (const auto& O : *Openings)
						{
							const auto G = O->AsObject(); const auto Type = G->GetStringField(TEXT("type"));
							const double Begin = G->GetNumberField(TEXT("offset"));
							Room.Gaps.Add({ static_cast<int32>(G->GetNumberField(TEXT("edgeIndex"))), Begin, Begin + G->GetNumberField(TEXT("width")), Type == TEXT("door") || Type == TEXT("void") });
						}
						Floor.Rooms.Add(MoveTemp(Room));
					}
					MakeWalls(Floor, Result.Scale); Building.Floors.Add(Data->GetIntegerField(TEXT("level")), MoveTemp(Floor));
				}
			Result.Buildings.Add(Object->GetStringField(TEXT("id")), MoveTemp(Building));
		}
		return Result;
	}
	struct FFinding
	{
		int32 Segments = 0, WallCrossings = 0, ClearanceFailures = 0, RestrictedVisits = 0, OutsideFloor = 0, OutdoorCrossings = 0, BadConnectors = 0, BadStamps = 0, ForbiddenTransit = 0;
		double MinimumClearanceCm = TNumericLimits<double>::Max();
		TMap<FString, double> OtherRooms;
		bool Unsafe() const { return WallCrossings || ClearanceFailures || RestrictedVisits || OutsideFloor || OutdoorCrossings || BadConnectors || BadStamps || ForbiddenTransit; }
	};
	FFinding Inspect(const FMap& Map, const FNavigationRouteResult& Route, const FNavigationRoutePoint& Start, const FNavigationRoutePoint& End)
	{
		FFinding Result;
		for (const auto& P : Route.Points)
		{
			const auto* B = Map.Buildings.Find(P.BuildingId);
			if (!B || !P.bHasWorldPosition || FVector2D::Distance(FVector2D(P.WorldPosition), (P.Position + B->Offset) * Map.Scale) > .01) ++Result.BadStamps;
		}
		for (int32 I = 1; I < Route.Points.Num(); ++I)
		{
			const auto& A = Route.Points[I - 1]; const auto& B = Route.Points[I];
			if (A.Floor != B.Floor)
			{
				if (A.ConnectorId.IsEmpty() || A.ConnectorId != B.ConnectorId || A.BuildingId != B.BuildingId
					|| (A.Floor != 0 && B.Floor != 0 && (A.ConnectorType == EInteriorNavNodeType::PathNode || A.ConnectorType != B.ConnectorType))) ++Result.BadConnectors;
				continue; // Floor transitions are authored abstract connectors, not floor-plane walking.
			}
			++Result.Segments;
			if (A.Floor == 0)
			{
				for (const auto& Owner : Map.Buildings)
					if (InteriorLength(FVector2D(A.WorldPosition) / Map.Scale - Owner.Value.Offset,
						FVector2D(B.WorldPosition) / Map.Scale - Owner.Value.Offset, Owner.Value.Polygon) * Map.Scale > .05) ++Result.OutdoorCrossings;
				continue;
			}
			if (A.BuildingId != B.BuildingId) continue; // Explicit building-link edges, covered by existing entrance tests.
			const auto* Building = Map.Buildings.Find(A.BuildingId); if (!Building) continue;
			const double Length = FVector2D::Distance(A.Position, B.Position);
			if ((Length - InteriorLength(A.Position, B.Position, Building->Polygon)) * Map.Scale > .05) ++Result.OutsideFloor;
			const auto* Floor = Building->Floors.Find(A.Floor); if (!Floor) continue;
			for (const auto& Wall : Floor->Walls)
			{
				const double Gap = SegmentDistance(A.Position, B.Position, Wall.A, Wall.B) * Map.Scale;
				Result.MinimumClearanceCm = FMath::Min(Result.MinimumClearanceCm, Gap);
				if (Gap < .001) ++Result.WallCrossings;
				if (Gap < Floor->Thickness / 2 + 20 - .05) ++Result.ClearanceFailures;
			}
			for (const auto& Room : Floor->Rooms) if (Room.bClosed)
			{
				const double Metres = InteriorLength(A.Position, B.Position, Room.Polygon) * Map.Scale / 100;
				if (Metres < .01) continue;
				if (Room.bRestricted) ++Result.RestrictedVisits;
				const bool Endpoint = (Start.BuildingId == A.BuildingId && Start.Floor == A.Floor && Inside(Start.Position, Room.Polygon))
					|| (End.BuildingId == A.BuildingId && End.Floor == A.Floor && Inside(End.Position, Room.Polygon));
				if (!Endpoint && !Room.bAllowTransit) ++Result.ForbiddenTransit;
				if (!Endpoint && !Room.Type.Equals(TEXT("Corridor"), ESearchCase::IgnoreCase) && !Room.Type.Equals(TEXT("Lift lobby"), ESearchCase::IgnoreCase))
					Result.OtherRooms.FindOrAdd(A.BuildingId + TEXT("|") + FString::FromInt(A.Floor) + TEXT("|") + Room.Id) += Metres;
			}
		}
		return Result;
	}
	TSharedRef<FJsonObject> Trace(const FNavigationRouteResult& Route)
	{
		auto Result = MakeShared<FJsonObject>(); TArray<TSharedPtr<FJsonValue>> Points;
		for (const auto& P : Route.Points)
		{
			auto Q = MakeShared<FJsonObject>(); Q->SetStringField(TEXT("building"), P.BuildingId); Q->SetNumberField(TEXT("floor"), P.Floor);
			Q->SetNumberField(TEXT("x"), P.Position.X); Q->SetNumberField(TEXT("y"), P.Position.Y); Q->SetStringField(TEXT("connector"), P.ConnectorId);
			Points.Add(MakeShared<FJsonValueObject>(Q));
		}
		Result->SetArrayField(TEXT("points"), Points); return Result;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FInNaviAccuracyControls, "InNavi.Navigation.Accuracy.Controls", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FInNaviAccuracyControls::RunTest(const FString& Parameters)
{
	using namespace InNaviAccuracy;
	const auto Original = FNavigationRoutePlanner::GetBackend();
	ON_SCOPE_EXIT { FNavigationRoutePlanner::SetBackend(Original); FNavigationRoutePlanner::SetGraphFiles({}, {}); FNavigationRoutePlanner::ClearGraphCache(); };
	FNavigationSearchFixture Fixture; Fixture.Interior->ClearLoadedInterior(); Fixture.Generator->ClearAllBuildings();
	const TArray<FVector2D> Boundary { {0,0}, {1600,0}, {1600,1000}, {0,1000} };
	auto* Building = Fixture.Generator->SpawnBuildingFromData(TEXT("ACCURACY"), TEXT("Accuracy"), Boundary, 1, 300, {});
	Fixture.Interior->LoadInteriorForBuilding(TEXT("ACCURACY")); FString Error;
	auto* Room = Fixture.Interior->CreateRoomFromFootprint({{500,300},{1000,300},{1000,700},{500,700}}, TEXT("CLASS"), TEXT("Classroom shortcut"), true, false, false, Error);
	if (!TestNotNull(TEXT("controlled room exists"), Room) || !TestNotNull(TEXT("controlled building exists"), Building)) return false;
	Room->RoomType = TEXT("Classroom");
	FInteriorOpening Left; Left.Id = TEXT("LEFT"); Left.EdgeIndex = 3; Left.Offset = 155; Left.Width = 90;
	FInteriorOpening Right = Left; Right.Id = TEXT("RIGHT"); Right.EdgeIndex = 1;
	Room->AddOpening(Left); Room->AddOpening(Right);
	FNavigationRoutePoint Start, End; Start.BuildingId = End.BuildingId = TEXT("ACCURACY"); Start.Position = {250,500}; End.Position = {1250,500};
	FMap Map; Map.Scale = 1;
	FBuilding B; B.Polygon = Boundary; FRoom R; R.Id = TEXT("CLASS"); R.Type = TEXT("Classroom"); R.Polygon = Room->GetFootprint();
	R.Gaps = {{3,155,245,true},{1,155,245,true}}; B.Floors.FindOrAdd(1).Rooms.Add(R); Map.Buildings.Add(TEXT("ACCURACY"), B);
	FNavigationRouteResult DeliberatelyWrong; DeliberatelyWrong.Points = {Start, End};
	for (auto& P : DeliberatelyWrong.Points) { P.bHasWorldPosition = true; P.WorldPosition = FVector(P.Position, 0); }
	Map.Buildings[TEXT("ACCURACY")].Floors[1].Rooms[0].Gaps.Reset(); MakeWalls(Map.Buildings[TEXT("ACCURACY")].Floors[1], 1);
	TestTrue(TEXT("independent oracle detects a deliberately injected wall crossing"), Inspect(Map, DeliberatelyWrong, Start, End).WallCrossings > 0);
	for (const auto Backend : {ENavigationRouteBackend::Dijkstra, ENavigationRouteBackend::NavMesh})
	{
		FNavigationRoutePlanner::SetBackend(Backend); FNavigationRoutePlanner::SetGraphFiles({}, {}); FNavigationRoutePlanner::ClearGraphCache();
		const FString Name = Backend == ENavigationRouteBackend::NavMesh ? TEXT("NavMesh") : TEXT("Dijkstra");
		for (int32 Mode = 0; Mode < 5; ++Mode)
		{
			Room->bIsPublic = Mode != 1; Room->bRequiresKey = Mode == 2;
			Room->RemoveOpening(TEXT("RIGHT")); Right.Type = Mode == 3 ? EInteriorOpeningType::Window : EInteriorOpeningType::Door; Room->AddOpening(Right);
			if (Mode == 4) { Room->RemoveOpening(TEXT("LEFT")); Room->RemoveOpening(TEXT("RIGHT")); }
			auto& Floor = Map.Buildings[TEXT("ACCURACY")].Floors[1];
			Floor.Rooms[0].bRestricted = Mode == 1 || Mode == 2;
			Floor.Rooms[0].Gaps = Mode == 4 ? TArray<FGap>() : TArray<FGap>{{3,155,245,true},{1,155,245,Mode != 3}};
			MakeWalls(Floor, 1);
			FNavigationRouteResult Route;
			if (!TestTrue(Name + TEXT(" can route around or through the controlled room"), FNavigationRoutePlanner::FindCampusRoute(*Fixture.Generator, *Fixture.Interior, Start, End, Route))) continue;
			const auto Finding = Inspect(Map, Route, Start, End);
			TestFalse(Name + TEXT(" does not cross a wall, window, restriction, clearance boundary or floor boundary"), Finding.Unsafe());
			TestEqual(Name + TEXT(" does not transit the classroom, including when public with two doors"), Finding.OtherRooms.Num(), 0);
			AddInfo(FString::Printf(TEXT("%s control %d: other-room traversals %d, wall crossings %d, clearance failures %d"), *Name, Mode, Finding.OtherRooms.Num(), Finding.WallCrossings, Finding.ClearanceFailures));
			FNavigationRoutePoint InsideRoom = Start; InsideRoom.Position = {750,650};
			if (Mode == 0)
			{
				FNavigationRoutePoint Oblique = Start; Oblique.Position = {250,350};
				for (const bool bLeaving : {false, true})
				{
					const auto& From = bLeaving ? InsideRoom : Oblique; const auto& To = bLeaving ? End : InsideRoom;
					if (TestTrue(Name + TEXT(" permits legitimate room arrival/departure through a door"), FNavigationRoutePlanner::FindCampusRoute(*Fixture.Generator, *Fixture.Interior, From, To, Route)))
					{
						const auto Entry = Inspect(Map, Route, From, To);
						TestFalse(Name + TEXT(" diagonal doorway crossing retains wall and jamb clearance"), Entry.Unsafe());
						TestEqual(Name + TEXT(" endpoint room is not mislabeled as a shortcut"), Entry.OtherRooms.Num(), 0);
					}
				}
			}
			else if (Mode == 1 || Mode == 2 || Mode == 4)
				TestFalse(Name + TEXT(" cannot enter a restricted or sealed room"), FNavigationRoutePlanner::FindCampusRoute(*Fixture.Generator, *Fixture.Interior, Start, InsideRoom, Route));
		}
		// Restore the authoring data for the other backend.
		Room->bIsPublic = true; Room->bRequiresKey = false; Right.Type = EInteriorOpeningType::Door;
		Room->RemoveOpening(TEXT("LEFT")); Room->RemoveOpening(TEXT("RIGHT")); Room->AddOpening(Left); Room->AddOpening(Right);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FInNaviOpeningClearance, "InNavi.Navigation.Accuracy.OpeningClearance",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FInNaviOpeningClearance::RunTest(const FString& Parameters)
{
	using namespace InNaviAccuracy;
	const auto Original = FNavigationRoutePlanner::GetBackend();
	ON_SCOPE_EXIT { FNavigationRoutePlanner::SetBackend(Original); FNavigationRoutePlanner::ClearGraphCache(); };
	struct FCase
	{
		const TCHAR* Name;
		float Width;
		double Y;
		TArray<FVector2D> Partition;
		bool bVoid = false;
		bool bReachable = true;
	};
	// Centimetres. The 90 cm case leaves 32 cm to both the lower jamb and the partition.
	const TArray<FCase> Cases = {
		{TEXT("clear"), 300, 410, {}},
		{TEXT("narrow"), 61, 500, {}},
		{TEXT("split door"), 300, 410, {{480,470},{480,530}}},
		{TEXT("split void"), 300, 590, {{480,470},{480,530}}, true},
		{TEXT("offset door"), 90, 487, {{490,519},{400,519}}},
		{TEXT("blocked"), 90, 500, {{480,430},{480,570}}, false, false}
	};
	for (const FCase& Case : Cases)
	{
		FNavigationSearchFixture Fixture;
		Fixture.Interior->ClearLoadedInterior();
		Fixture.Generator->ClearAllBuildings();
		const FString Id = TEXT("GAPS");
		FMap Map;
		auto& Building = Map.Buildings.Add(Id);
		Building.Polygon = {{0,0},{1600,0},{1600,1000},{0,1000}};
		Fixture.Generator->SpawnBuildingFromData(Id, Id, Building.Polygon, 1, 300, {});
		Fixture.Interior->LoadInteriorForBuilding(Id);
		auto& Floor = Building.Floors.Add(1);
		FRoom Office;
		Office.Id = TEXT("OFFICE");
		Office.Polygon = {{500,300},{1000,300},{1000,700},{500,700}};
		FString Error;
		auto* Room = Fixture.Interior->CreateRoomFromFootprint(Office.Polygon, Office.Id, Office.Id, true, false, false, Error);
		if (!TestNotNull(TEXT("office ") + Error, Room)) return false;
		FInteriorOpening Opening;
		Opening.Id = TEXT("WEST");
		Opening.Type = Case.bVoid ? EInteriorOpeningType::Void : EInteriorOpeningType::Door;
		Opening.EdgeIndex = 3;
		Opening.Offset = 200 - Case.Width / 2;
		Opening.Width = Case.Width;
		Room->AddOpening(Opening);
		Office.Gaps.Add({3, Opening.Offset, Opening.Offset + Opening.Width, true});
		Floor.Rooms.Add(Office);
		if (!Case.Partition.IsEmpty())
		{
			const auto* Wall = Fixture.Interior->CreateWallFromPoints(Case.Partition, TEXT("PARTITION"), Error);
			if (!TestNotNull(TEXT("partition ") + Error, Wall)) return false;
			auto& Partition = Floor.Rooms.AddDefaulted_GetRef();
			Partition.bClosed = false;
			Partition.Polygon = Case.Partition;
		}
		MakeWalls(Floor, Map.Scale);
		FNavigationRoutePoint InsideRoom, Outside;
		InsideRoom.BuildingId = Outside.BuildingId = Id;
		InsideRoom.Position = {750,Case.Y};
		Outside.Position = {250,Case.Y};
		for (const auto Backend : {ENavigationRouteBackend::Dijkstra, ENavigationRouteBackend::NavMesh})
		{
			FNavigationRoutePlanner::SetBackend(Backend);
			FNavigationRoutePlanner::ClearGraphCache();
			for (bool bLeaving : {false, true})
			{
				const auto& From = bLeaving ? InsideRoom : Outside;
				const auto& To = bLeaving ? Outside : InsideRoom;
				const FString Label = FString::Printf(TEXT("%s %s %s"), Case.Name,
					Backend == ENavigationRouteBackend::NavMesh ? TEXT("NavMesh") : TEXT("Dijkstra"),
					bLeaving ? TEXT("leaving") : TEXT("entering"));
				FNavigationRouteResult Route;
				const bool bFound = FNavigationRoutePlanner::FindCampusRoute(*Fixture.Generator, *Fixture.Interior, From, To, Route);
				TestEqual(Label + TEXT(" reachability"), bFound, Case.bReachable);
				if (!bFound) continue;
				TestTrue(Label + TEXT(" connects both endpoints"), Route.Points.Num() >= 2 &&
					Route.Points[0].Position.Equals(From.Position) && Route.Points.Last().Position.Equals(To.Position));
				TestFalse(Label + TEXT(" maintains full wall clearance"), Inspect(Map, Route, From, To).Unsafe());
				TestEqual(Label + TEXT(" marks only real doors"), Route.Points.ContainsByPredicate(
					[](const FNavigationRoutePoint& P) { return P.bIsDoorway; }), !Case.bVoid);
			}
		}
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FInNaviRealRouteAccuracy, "InNavi.Navigation.Accuracy.RealProject", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FInNaviRealRouteAccuracy::RunTest(const FString& Parameters)
{
	using namespace InNaviAccuracy;
	const auto Original = FNavigationRoutePlanner::GetBackend(); const auto Verbosity = LogTemp.GetVerbosity();
	ON_SCOPE_EXIT { FNavigationRoutePlanner::SetBackend(Original); FNavigationRoutePlanner::SetGraphFiles({}, {}); FNavigationRoutePlanner::ClearGraphCache(); LogTemp.SetVerbosity(Verbosity); };
	FNavigationSearchFixture Fixture; Fixture.Interior->ClearLoadedInterior(); Fixture.Generator->ClearAllBuildings();
	const FString File = FPaths::ProjectDir() / TEXT("Data/E2_Filled.json");
	FString Json; TSharedPtr<FJsonObject> Root; FFileHelper::LoadFileToString(Json, *File);
	if (!TestTrue(TEXT("accuracy source JSON parses"), FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Json), Root))) return false;
	const FMap Map = InNaviAccuracy::Read(Root); const FString Id = TEXT("SQL-1161271361");
	if (!TestTrue(TEXT("accuracy project loads"), Fixture.Generator->LoadBuildingsFromFile(File) > 0)) return false;
	Fixture.Interior->LoadInteriorForBuilding(Id); FNavigationRoutePlanner::SetGraphFiles({}, {}); LogTemp.SetVerbosity(ELogVerbosity::Error);
	LayoutValidation::FReport Connectivity;
	FNavigationRoutePlanner::ValidateLayoutConnectivity(*Fixture.Generator, *Fixture.Interior, FString(), Connectivity);
	TestEqual(TEXT("all authored rooms checked"), Connectivity.RoomsChecked, 209);
	TestFalse(TEXT("no unreachable destinations"), Connectivity.HasErrors());
	TArray<FEndpoint> Endpoints; TArray<FQuery> Queries; TArray<int32> Levels; Map.Buildings[Id].Floors.GetKeys(Levels); Levels.Sort();
	TMap<int32, TArray<int32>> ByFloor;
	for (const int32 Level : Levels)
	{
		auto Rooms = Map.Buildings[Id].Floors[Level].Rooms; Rooms.Sort([](const auto& A, const auto& B) { return A.Id < B.Id; });
		for (const auto& Room : Rooms) if (Room.bClosed && !Room.bRestricted)
		{
			FNavigationRoutePoint P; P.BuildingId = Id; P.Floor = Level;
			if (FNavigationRoutePlanner::FindRoomDestination(*Fixture.Generator, *Fixture.Interior, Id, Level, Room.Polygon, P.Position))
				ByFloor.FindOrAdd(Level).Add(Endpoints.Add({P, Room.Id}));
		}
		const auto& Places = ByFloor.FindOrAdd(Level);
		for (int32 A = 0; A < Places.Num(); ++A) for (int32 B = A + 1; B < Places.Num(); ++B) Queries.Add({Places[A], Places[B], TEXT("same_floor"), {}});
	}
	for (int32 A = 0; A < Levels.Num(); ++A) for (int32 B = A + 1; B < Levels.Num(); ++B)
		for (int32 Sample = 0; Sample < 3; ++Sample)
		{
			const auto& From = ByFloor[Levels[A]]; const auto& To = ByFloor[Levels[B]];
			if (From.IsEmpty() || To.IsEmpty()) continue;
			FNavigationRoutePreferences Prefs; Prefs.bAllowLift = Sample != 2; Prefs.bAllowStairs = Sample != 1; Prefs.bAllowEscalator = Sample == 0;
			Queries.Add({From[(Sample * 7) % From.Num()], To[(Sample * 11 + 1) % To.Num()], TEXT("cross_floor"), Prefs});
		}
	// Approaches outside a room's separate doors probe shortcuts. An approach may lie in a
	// neighbouring public study area rather than in an unlabelled corridor.
	for (const int32 Level : Levels) for (const auto& Room : Map.Buildings[Id].Floors[Level].Rooms)
	{
		TArray<FVector2D> Approaches;
		for (const auto& Gap : Room.Gaps) if (Gap.bWalkable && Room.Polygon.IsValidIndex(Gap.Edge))
		{
			const auto A = Room.Polygon[Gap.Edge], B = Room.Polygon[(Gap.Edge + 1) % Room.Polygon.Num()];
			const auto D = (B - A).GetSafeNormal(); const auto Door = A + D * ((Gap.Begin + Gap.End) / (2 * Map.Scale));
			for (const double Sign : {-1.0, 1.0})
			{
				const auto P = Door + FVector2D(-D.Y, D.X) * (80 * Sign / Map.Scale); FString Error;
				if (!Inside(P, Room.Polygon) && FNavigationRoutePlanner::IsValidPoint(*Fixture.Generator->FindBuildingById(Id), *Fixture.Interior, Map.Scale, Level, P, Error)) { Approaches.Add(P); break; }
			}
		}
		if (Approaches.Num() < 2) continue;
		FNavigationRoutePoint A, B; A.BuildingId = B.BuildingId = Id; A.Floor = B.Floor = Level; A.Position = Approaches[0]; B.Position = Approaches.Last();
		Queries.Add({Endpoints.Add({A, Room.Id + TEXT(" outside first door")}), Endpoints.Add({B, Room.Id + TEXT(" outside last door")}), TEXT("door_approaches"), {}});
	}
	// Pin coverage as well as parity. Both planners can lose the same destinations or
	// skip the same probes if shared endpoint selection regresses.
	TestEqual(TEXT("E2/3 query count"), Queries.Num(), 2611);
	auto Report = MakeShared<FJsonObject>(); Report->SetStringField(TEXT("project"), TEXT("Data/E2_Filled.json")); Report->SetStringField(TEXT("recorded_utc"), FDateTime::UtcNow().ToIso8601());
	Report->SetStringField(TEXT("method"), TEXT("Independent raw-JSON oracle; analytic complete-segment/polygon intersections, door/window/void gaps, 20cm wall gap plus half wall thickness (0.05cm tolerance). Non-endpoint room occupancy over 1cm is forbidden unless allowTransit=true or automatic Corridor/Lift lobby/Study area. Other-room counts still include permitted study areas for comparison with the pre-rule audit. Abstract floor/building links are not floor-plane walks."));
	Report->SetNumberField(TEXT("queries_per_backend"), Queries.Num()); TArray<bool> Found[2]; TArray<TSharedPtr<FJsonValue>> Corpus, Points;
	for (const auto& P : Endpoints) { auto E = MakeShared<FJsonObject>(); E->SetStringField(TEXT("label"), P.Label); E->SetNumberField(TEXT("floor"), P.Point.Floor); E->SetNumberField(TEXT("x"), P.Point.Position.X); E->SetNumberField(TEXT("y"), P.Point.Position.Y); Points.Add(MakeShared<FJsonValueObject>(E)); }
	for (const auto& Q : Queries) { auto E = MakeShared<FJsonObject>(); E->SetNumberField(TEXT("from"), Q.From); E->SetNumberField(TEXT("to"), Q.To); E->SetStringField(TEXT("kind"), Q.Kind); E->SetBoolField(TEXT("lift"), Q.Preferences.bAllowLift); E->SetBoolField(TEXT("stairs"), Q.Preferences.bAllowStairs); E->SetBoolField(TEXT("escalator"), Q.Preferences.bAllowEscalator); Corpus.Add(MakeShared<FJsonValueObject>(E)); }
	Report->SetArrayField(TEXT("endpoints"), Points); Report->SetArrayField(TEXT("queries"), Corpus);
	TMap<FString, FString> RoomTypes;
	for (const auto& Building : Map.Buildings) for (const auto& Floor : Building.Value.Floors)
		for (const auto& Room : Floor.Value.Rooms) RoomTypes.Add(Building.Key + TEXT("|") + FString::FromInt(Floor.Key) + TEXT("|") + Room.Id, Room.Type);
	for (int32 Backend = 0; Backend < 2; ++Backend)
	{
		FNavigationRoutePlanner::SetBackend(Backend == 0 ? ENavigationRouteBackend::Dijkstra : ENavigationRouteBackend::NavMesh); FNavigationRoutePlanner::ClearGraphCache();
		int32 Reached = 0, Unsafe = 0, Shortcuts = 0, Segments = 0, Crossings = 0, Clearances = 0, Restricted = 0, Bounds = 0, Outdoor = 0, Connectors = 0, Stamps = 0, Forbidden = 0;
		double Minimum = TNumericLimits<double>::Max(); TMap<FString, int32> Rooms, ByType, ShortcutKinds, FoundKinds;
		TSet<FString> ExampleKinds; int32 LabExamples = 0;
		TArray<TSharedPtr<FJsonValue>> Examples, UnsafeExamples; TArray<TSharedPtr<FJsonValue>> Failed;
		for (int32 I = 0; I < Queries.Num(); ++I)
		{
			if (I % 500 == 0) UE_LOG(LogRouteAccuracy, Display, TEXT("%s: auditing query %d/%d"), Backend == 0 ? TEXT("Dijkstra") : TEXT("NavMesh"), I, Queries.Num());
			const auto& Q = Queries[I]; const auto& From = Endpoints[Q.From].Point; const auto& To = Endpoints[Q.To].Point; FNavigationRouteResult Route;
			const bool Success = FNavigationRoutePlanner::FindCampusRoute(*Fixture.Generator, *Fixture.Interior, From, To, Route, Q.Preferences); Found[Backend].Add(Success);
			if (!Success) { Failed.Add(MakeShared<FJsonValueNumber>(I)); continue; } ++Reached; ++FoundKinds.FindOrAdd(Q.Kind);
			const auto F = Inspect(Map, Route, From, To); Segments += F.Segments; Crossings += F.WallCrossings; Clearances += F.ClearanceFailures; Restricted += F.RestrictedVisits;
			Forbidden += F.ForbiddenTransit ? 1 : 0;
			Bounds += F.OutsideFloor; Outdoor += F.OutdoorCrossings; Connectors += F.BadConnectors; Stamps += F.BadStamps; Minimum = FMath::Min(Minimum, F.MinimumClearanceCm);
			Unsafe += F.Unsafe() ? 1 : 0; Shortcuts += F.OtherRooms.IsEmpty() ? 0 : 1;
			if (!F.OtherRooms.IsEmpty()) ++ShortcutKinds.FindOrAdd(Q.Kind);
			TSet<FString> Types; bool NewExampleKind = false;
			for (const auto& Room : F.OtherRooms)
			{
				++Rooms.FindOrAdd(Room.Key); const FString Type = RoomTypes.FindRef(Room.Key); Types.Add(Type);
				TArray<FString> Parts; Room.Key.ParseIntoArray(Parts, TEXT("|"));
				NewExampleKind |= !ExampleKinds.Contains(Parts[1] + TEXT("|") + Type);
			}
			for (const auto& Type : Types) ++ByType.FindOrAdd(Type);
			const bool SaveShortcut = !F.OtherRooms.IsEmpty() && Examples.Num() < 60 && (NewExampleKind || (Types.Contains(TEXT("Lab")) && LabExamples < 16));
			if ((F.Unsafe() && UnsafeExamples.Num() < 12) || SaveShortcut)
			{
				auto E = Trace(Route); E->SetNumberField(TEXT("query"), I); E->SetStringField(TEXT("from"), Endpoints[Q.From].Label); E->SetStringField(TEXT("to"), Endpoints[Q.To].Label);
				auto Visited = MakeShared<FJsonObject>(); for (const auto& Room : F.OtherRooms) Visited->SetNumberField(Room.Key, Room.Value); E->SetObjectField(TEXT("intermediate_rooms_metres"), Visited);
				E->SetNumberField(TEXT("wall_crossings"), F.WallCrossings); E->SetNumberField(TEXT("clearance_failures"), F.ClearanceFailures);
				E->SetNumberField(TEXT("forbidden_room_transit_segments"), F.ForbiddenTransit);
				E->SetNumberField(TEXT("outside_floor_segments"), F.OutsideFloor); E->SetNumberField(TEXT("outdoor_building_crossings"), F.OutdoorCrossings);
				if (F.Unsafe()) UnsafeExamples.Add(MakeShared<FJsonValueObject>(E));
				else
				{
					Examples.Add(MakeShared<FJsonValueObject>(E)); LabExamples += Types.Contains(TEXT("Lab")) ? 1 : 0;
					for (const auto& Room : F.OtherRooms) { TArray<FString> Parts; Room.Key.ParseIntoArray(Parts, TEXT("|")); ExampleKinds.Add(Parts[1] + TEXT("|") + RoomTypes.FindRef(Room.Key)); }
				}
			}
		}
		auto Summary = MakeShared<FJsonObject>(); Summary->SetNumberField(TEXT("found"), Reached); Summary->SetNumberField(TEXT("segments_checked"), Segments); Summary->SetNumberField(TEXT("unsafe_routes"), Unsafe);
		Summary->SetNumberField(TEXT("solid_room_wall_crossings"), Crossings); Summary->SetNumberField(TEXT("room_wall_clearance_failures"), Clearances); Summary->SetNumberField(TEXT("restricted_room_visits"), Restricted);
		Summary->SetNumberField(TEXT("outside_floor_segments"), Bounds); Summary->SetNumberField(TEXT("outdoor_building_crossings"), Outdoor); Summary->SetNumberField(TEXT("invalid_floor_connectors"), Connectors); Summary->SetNumberField(TEXT("world_coordinate_errors"), Stamps);
		Summary->SetNumberField(TEXT("routes_through_other_rooms"), Shortcuts); Summary->SetNumberField(TEXT("minimum_room_wall_clearance_cm"), Minimum);
		Summary->SetNumberField(TEXT("forbidden_room_transits"), Forbidden);
		auto Visits = MakeShared<FJsonObject>(); for (const auto& Room : Rooms) Visits->SetNumberField(Room.Key, Room.Value); Summary->SetObjectField(TEXT("intermediate_room_route_counts"), Visits);
		auto TypesJson = MakeShared<FJsonObject>(); for (const auto& Type : ByType) TypesJson->SetNumberField(Type.Key, Type.Value); Summary->SetObjectField(TEXT("routes_by_intermediate_room_type"), TypesJson);
		auto KindJson = MakeShared<FJsonObject>(); for (const auto& Kind : FoundKinds) { auto K = MakeShared<FJsonObject>(); K->SetNumberField(TEXT("found"), Kind.Value); K->SetNumberField(TEXT("through_other_rooms"), ShortcutKinds.FindRef(Kind.Key)); KindJson->SetObjectField(Kind.Key, K); } Summary->SetObjectField(TEXT("query_kinds"), KindJson);
		Summary->SetArrayField(TEXT("shortcut_examples"), Examples); Summary->SetArrayField(TEXT("unsafe_examples"), UnsafeExamples); Summary->SetArrayField(TEXT("unreachable_queries"), Failed);
		const FString Name = Backend == 0 ? TEXT("dijkstra") : TEXT("navmesh"); Report->SetObjectField(Name, Summary);
		AddInfo(FString::Printf(TEXT("%s accuracy: %d/%d routes found, %d segments; unsafe %d (wall %d, clearance %d, restricted %d, outside floor %d, outdoor %d, connectors %d, stamps %d); %d routes traverse another room; min room-wall clearance %.4f cm"), *Name, Reached, Queries.Num(), Segments, Unsafe, Crossings, Clearances, Restricted, Bounds, Outdoor, Connectors, Stamps, Shortcuts, Minimum));
		TestEqual(Name + TEXT(" has no independently detected unsafe routes"), Unsafe, 0);
		TestEqual(Name + TEXT(" has no forbidden room transits"), Forbidden, 0);
		TestEqual(Name + TEXT(" reachable same-floor room pairs"), FoundKinds.FindRef(TEXT("same_floor")), 2377);
		TestEqual(Name + TEXT(" reachable cross-floor probes"), FoundKinds.FindRef(TEXT("cross_floor")), 135);
		TestEqual(Name + TEXT(" reachable door approaches"), FoundKinds.FindRef(TEXT("door_approaches")), 98);
	}
	int32 Mismatches = 0;
	for (int32 I = 0; I < Queries.Num(); ++I)
	{
		if (Found[0][I] == Found[1][I]) continue;
		if (++Mismatches <= 10) AddInfo(FString::Printf(TEXT("Query %d: %s to %s, Dijkstra=%d NavMesh=%d"), I,
			*Endpoints[Queries[I].From].Label, *Endpoints[Queries[I].To].Label, int32(Found[0][I]), int32(Found[1][I])));
	}
	TestEqual(TEXT("E2/3 reachability disagreements"), Mismatches, 0);
	Report->SetNumberField(TEXT("reachability_disagreements"), Mismatches); AddInfo(FString::Printf(TEXT("Reachability disagreements: %d"), Mismatches));
	FString Output; FJsonSerializer::Serialize(Report, TJsonWriterFactory<>::Create(&Output));
	const FString Directory = FPaths::ProjectSavedDir() / TEXT("Performance"); IFileManager::Get().MakeDirectory(*Directory, true);
	TestTrue(TEXT("accuracy report saved"), FFileHelper::SaveStringToFile(Output, *(Directory / TEXT("navigation-accuracy.json"))));
	return true;
}

#endif
