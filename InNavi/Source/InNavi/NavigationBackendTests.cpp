#if WITH_DEV_AUTOMATION_TESTS

#include "UiTestFixture.h"
#include "NavigationNavMesh.h"
#include "MobileRealSource.h"
#include "Dom/JsonObject.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformMemory.h"
#include "Misc/AutomationTest.h"
#include "Misc/EngineVersion.h"
#include "Misc/FileHelper.h"
#include "Misc/ScopeExit.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"

namespace InNaviBackendTests
{
	double Percentile(TArray<double> Values, double P)
	{
		if (Values.IsEmpty()) return 0;
		Values.Sort(); return Values[FMath::Clamp(FMath::CeilToInt(P * Values.Num()) - 1, 0, Values.Num() - 1)];
	}
	TSharedRef<FJsonObject> Samples(const TArray<double>& Times)
	{
		auto Result = MakeShared<FJsonObject>();
		Result->SetNumberField(TEXT("count"), Times.Num());
		Result->SetNumberField(TEXT("p50_ms"), Percentile(Times, .5));
		Result->SetNumberField(TEXT("p95_ms"), Percentile(Times, .95));
		Result->SetNumberField(TEXT("max_ms"), Percentile(Times, 1));
		return Result;
	}
	double Length(const FNavigationRouteResult& Route)
	{
		double Metres = 0;
		for (int32 I = 1; I < Route.Points.Num(); ++I) Metres += FVector::Distance(Route.Points[I - 1].WorldPosition, Route.Points[I].WorldPosition) / 100;
		return Metres;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FInNaviNavMeshGeometryTest, "InNavi.Navigation.NavMesh.Geometry",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FInNaviNavMeshGeometryTest::RunTest(const FString& Parameters)
{
	const TArray<FVector2D> Boundary { {0, 0}, {100, 0}, {100, 100}, {0, 100} };
	auto Mesh = FNavigationNavMesh::Build(Boundary, { { {50, 0}, {50, 70} } }, {}, 3);
	if (!TestTrue(TEXT("an authored floor builds a polygon mesh"), Mesh.IsValid())) return false;
	TArray<FVector2D> Path;
	TestTrue(TEXT("Detour routes around the open wall"), Mesh->FindPath({20, 20}, {80, 20}, 1, Path));
	TestTrue(TEXT("the route has turns"), Path.Num() > 2);
	for (int32 I = 1; I < Path.Num(); ++I)
	{
		const auto A = Path[I - 1], B = Path[I];
		if ((A.X < 50 && B.X >= 50) || (B.X < 50 && A.X >= 50))
			TestTrue(TEXT("crossing clears the end of the wall"), FMath::Lerp(A.Y, B.Y, (50 - A.X) / (B.X - A.X)) >= 73);
	}
	auto Sealed = FNavigationNavMesh::Build(Boundary, { { {50, 0}, {50, 100} } }, {}, 3);
	TestTrue(TEXT("disconnected islands still build"), Sealed.IsValid());
	if (Sealed) TestFalse(TEXT("a partial Detour corridor is not an arrival"), Sealed->FindPath({20, 20}, {80, 20}, 1, Path));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FInNaviBackendBenchmark, "InNavi.Performance.NavigationBackends",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FInNaviBackendBenchmark::RunTest(const FString& Parameters)
{
	using namespace InNaviBackendTests;
	const auto Original = FNavigationRoutePlanner::GetBackend();
	ON_SCOPE_EXIT { FNavigationRoutePlanner::SetBackend(Original); FNavigationRoutePlanner::SetGraphFiles({}, {}); FNavigationRoutePlanner::ClearGraphCache(); };
	FNavigationRoutePlanner::SetGraphFiles({}, {});
	auto Report = MakeShared<FJsonObject>();
	Report->SetStringField(TEXT("cpu"), FPlatformMisc::GetCPUBrand().TrimStartAndEnd());
	Report->SetNumberField(TEXT("physical_cores"), FPlatformMisc::NumberOfCores());
	Report->SetNumberField(TEXT("ram_gb"), FPlatformMemory::GetConstants().TotalPhysicalGB);
	Report->SetStringField(TEXT("engine"), FEngineVersion::Current().ToString());
	Report->SetStringField(TEXT("recorded_utc"), FDateTime::UtcNow().ToIso8601());
	Report->SetStringField(TEXT("platform"), TEXT("Windows editor, Development, null RHI; not Android device timings"));
	Report->SetStringField(TEXT("method"), TEXT("Identical sorted endpoints; files disabled; 3 cache-cold trials, 48 warm queries per backend. Cold order alternates. Route generation, connector search and result conversion included. Payload bytes exclude allocator overhead and process peak memory."));
	TArray<TSharedPtr<FJsonValue>> Cases;
	for (const FString File : { TEXT("../docs/test-data/e2-test-fixture.json"), TEXT("../docs/test-data/entrance-test-2-with-doors.json"), TEXT("Data/E2_Filled.json") })
	{
		FNavigationSearchFixture Fixture;
		Fixture.Interior->ClearLoadedInterior(); Fixture.Generator->ClearAllBuildings();
		if (!TestTrue(TEXT("benchmark project loads: ") + File, Fixture.Generator->LoadBuildingsFromFile(FPaths::ProjectDir() / File) > 0)) continue;
		const FString Open = File.Contains(TEXT("entrance-test")) ? TEXT("A") : File.Contains(TEXT("E2_Filled")) ? TEXT("SQL-1161271361") : TEXT("E2");
		TArray<FNavigationRoutePoint> Points;
		const TArray<FString> Ids = File.Contains(TEXT("entrance-test")) ? TArray<FString>{TEXT("A"), TEXT("B"), TEXT("C")} : TArray<FString>{Open};
		for (const auto& Id : Ids)
		{
			Fixture.Interior->LoadInteriorForBuilding(Id); Fixture.Nav->SetNavigationContext(Fixture.Generator, Fixture.Interior);
			auto Rooms = Fixture.Nav->GetSelectableRooms();
			Rooms.Sort([](const auto& A, const auto& B) { return A.Floor == B.Floor ? A.RoomId < B.RoomId : A.Floor < B.Floor; });
			for (const auto& Room : Rooms)
			{
				if (Room.Floor == 0) continue;
				FNavigationRoutePoint P; P.BuildingId = Id; P.Floor = Room.Floor;
				const auto* Building = Fixture.Generator->FindBuildingById(Id);
				FString Error;
				if (Building && FNavigationRoutePlanner::IsValidPoint(*Building, *Fixture.Interior, Fixture.Generator->GetScale(), Room.Floor, Room.Centroid, Error))
				{ P.Position = Room.Centroid; Points.Add(P); }
			}
		}
		if (!TestTrue(TEXT("benchmark has enough endpoints"), Points.Num() >= 4)) continue;
		auto Case = MakeShared<FJsonObject>(); Case->SetStringField(TEXT("project"), File); Case->SetNumberField(TEXT("endpoints"), Points.Num());
		TArray<FNavigationRouteResult> Routes[2];
		TArray<double> Cold[2], Warm[2];
		for (int32 Trial = 0; Trial < 3; ++Trial) for (int32 Order = 0; Order < 2; ++Order)
		{
			const int32 B = (Trial + Order) % 2;
			FNavigationRoutePlanner::SetBackend(B == 0 ? ENavigationRouteBackend::Dijkstra : ENavigationRouteBackend::NavMesh);
			FNavigationRoutePlanner::ClearGraphCache(); FNavigationRouteResult Route;
			const double Started = FPlatformTime::Seconds();
			FNavigationRoutePlanner::FindCampusRoute(*Fixture.Generator, *Fixture.Interior, Points[0], Points.Last(), Route);
			Cold[B].Add((FPlatformTime::Seconds() - Started) * 1000);
		}
		for (int32 B = 0; B < 2; ++B)
		{
			FNavigationRoutePlanner::SetBackend(B == 0 ? ENavigationRouteBackend::Dijkstra : ENavigationRouteBackend::NavMesh);
			FNavigationRoutePlanner::ClearGraphCache();
			FNavigationRouteResult Prime;
			FNavigationRoutePlanner::FindCampusRoute(*Fixture.Generator, *Fixture.Interior, Points[0], Points.Last(), Prime);
			TArray<double> Preparation, Search, SuccessfulTimes; int32 Found = 0; double TotalLength = 0; int64 GraphBytes = 0, MeshBytes = 0; int32 Vertices = 0, Edges = 0, Polygons = 0;
			for (int32 I = 0; I < 48; ++I)
			{
				const auto& From = Points[(I * 5) % Points.Num()];
				const auto& To = Points[(I * 13 + Points.Num() / 2 + 1) % Points.Num()];
				FNavigationRouteResult Route; const double Started = FPlatformTime::Seconds();
				const bool Success = FNavigationRoutePlanner::FindCampusRoute(*Fixture.Generator, *Fixture.Interior, From, To, Route);
				Warm[B].Add((FPlatformTime::Seconds() - Started) * 1000);
				if (Success)
				{
					SuccessfulTimes.Add(Warm[B].Last());
					++Found; TotalLength += Length(Route);
					TestTrue(TEXT("exact start preserved"), Route.Points[0].Position.Equals(From.Position, .001) && Route.Points[0].Floor == From.Floor);
					TestTrue(TEXT("exact destination preserved"), Route.Points.Last().Position.Equals(To.Position, .001) && Route.Points.Last().Floor == To.Floor);
				}
				const auto& M = Route.Metrics; Preparation.Add(M.PreparationMs); Search.Add(M.SearchMs);
				GraphBytes = FMath::Max(GraphBytes, M.GraphBytes); MeshBytes = FMath::Max(MeshBytes, M.MeshBytes);
				Vertices = FMath::Max(Vertices, M.Vertices); Edges = FMath::Max(Edges, M.Edges); Polygons = FMath::Max(Polygons, M.Polygons);
				Routes[B].Add(MoveTemp(Route));
			}
			auto Backend = MakeShared<FJsonObject>();
			Backend->SetObjectField(TEXT("cold"), Samples(Cold[B])); Backend->SetObjectField(TEXT("warm"), Samples(Warm[B]));
			Backend->SetObjectField(TEXT("warm_successful"), Samples(SuccessfulTimes));
			Backend->SetObjectField(TEXT("warm_preparation"), Samples(Preparation)); Backend->SetObjectField(TEXT("warm_connector_search"), Samples(Search));
			Backend->SetNumberField(TEXT("found"), Found); Backend->SetNumberField(TEXT("total_route_metres"), TotalLength);
			Backend->SetNumberField(TEXT("graph_allocated_bytes_max"), GraphBytes); Backend->SetNumberField(TEXT("mesh_payload_bytes_max"), MeshBytes);
			Backend->SetNumberField(TEXT("vertices_max"), Vertices); Backend->SetNumberField(TEXT("directed_edges_max"), Edges); Backend->SetNumberField(TEXT("mesh_polygons_max"), Polygons);
			TestTrue(TEXT("the backend finds routes in the benchmark corpus"), Found > 0);
			Case->SetObjectField(B == 0 ? TEXT("dijkstra") : TEXT("navmesh"), Backend);
			AddInfo(FString::Printf(TEXT("%s %s: cold p50 %.2f ms; warm p50 %.2f / p95 %.2f ms; %d/48 found; graph %lld B, mesh %lld B; %d vertices, %d edges, %d polygons"), *File, B == 0 ? TEXT("Dijkstra") : TEXT("NavMesh"), Percentile(Cold[B], .5), Percentile(Warm[B], .5), Percentile(Warm[B], .95), Found, GraphBytes, MeshBytes, Vertices, Edges, Polygons));
		}
		int32 Mismatches = 0; TArray<TSharedPtr<FJsonValue>> Details;
		for (int32 I = 0; I < Routes[0].Num(); ++I)
		{
			const bool A = Routes[0][I].Error.IsEmpty(), B = Routes[1][I].Error.IsEmpty();
			if (A != B) ++Mismatches;
			auto Detail = MakeShared<FJsonObject>(); Detail->SetNumberField(TEXT("query"), I);
			const auto& From = Points[(I * 5) % Points.Num()];
			const auto& To = Points[(I * 13 + Points.Num() / 2 + 1) % Points.Num()];
			Detail->SetStringField(TEXT("from_building"), From.BuildingId); Detail->SetNumberField(TEXT("from_floor"), From.Floor);
			Detail->SetNumberField(TEXT("from_x"), From.Position.X); Detail->SetNumberField(TEXT("from_y"), From.Position.Y);
			Detail->SetStringField(TEXT("to_building"), To.BuildingId); Detail->SetNumberField(TEXT("to_floor"), To.Floor);
			Detail->SetNumberField(TEXT("to_x"), To.Position.X); Detail->SetNumberField(TEXT("to_y"), To.Position.Y);
			Detail->SetBoolField(TEXT("dijkstra_found"), A); Detail->SetBoolField(TEXT("navmesh_found"), B);
			Detail->SetStringField(TEXT("dijkstra_error"), Routes[0][I].Error); Detail->SetStringField(TEXT("navmesh_error"), Routes[1][I].Error);
			Detail->SetNumberField(TEXT("dijkstra_metres"), Length(Routes[0][I])); Detail->SetNumberField(TEXT("navmesh_metres"), Length(Routes[1][I]));
			Detail->SetNumberField(TEXT("dijkstra_ms"), Warm[0][I]); Detail->SetNumberField(TEXT("navmesh_ms"), Warm[1][I]);
			Details.Add(MakeShared<FJsonValueObject>(Detail));
		}
		Case->SetNumberField(TEXT("reachability_mismatches"), Mismatches); Case->SetArrayField(TEXT("queries"), Details);
		TestEqual(TEXT("NavMesh preserves benchmark reachability: ") + File, Mismatches, 0);
		Cases.Add(MakeShared<FJsonValueObject>(Case));
	}
	Report->SetArrayField(TEXT("cases"), Cases);
	TArray<TSharedPtr<FJsonValue>> MobileCases;
	for (const FString File : {TEXT("../docs/test-data/entrance-test-2-with-doors.json"), TEXT("Data/E2_Filled.json")})
	{
		FMobileRealSource Source(FPaths::ConvertRelativePathToFull(FPaths::ProjectDir() / File));
		FNavigationRoutePlanner::SetGraphFiles({}, {});
		const auto Sites = Source.ListSites();
		if (!TestTrue(TEXT("mobile benchmark has a site"), !Sites.IsEmpty())) continue;
		auto Places = Source.SearchPlaces(Sites[0].Id, TEXT(""), FMobilePlaceFilter());
		Places.Sort([](const auto& A, const auto& B) { return A.Id < B.Id; });
		if (!TestTrue(TEXT("mobile benchmark has places"), Places.Num() >= 4)) continue;
		auto Case = MakeShared<FJsonObject>(); Case->SetStringField(TEXT("project"), File);
		TArray<bool> Success[2];
		for (int32 B = 0; B < 2; ++B)
		{
			FNavigationRoutePlanner::SetBackend(B == 0 ? ENavigationRouteBackend::Dijkstra : ENavigationRouteBackend::NavMesh);
			FNavigationRoutePlanner::ClearGraphCache();
			FMobileRouteRequest Prime; Prime.FromPlaceId = Places[0].Id; Prime.ToPlaceId = Places.Last().Id;
			const double Started = FPlatformTime::Seconds(); const auto First = Source.FindRoute(Prime);
			auto Backend = MakeShared<FJsonObject>(); Backend->SetNumberField(TEXT("cold_ms"), (FPlatformTime::Seconds() - Started) * 1000);
			Backend->SetBoolField(TEXT("cold_found"), First.bFound);
			TArray<double> Times; int32 Found = 0;
			for (int32 I = 0; I < 24; ++I)
			{
				FMobileRouteRequest Request; Request.FromPlaceId = Places[(I * 5) % Places.Num()].Id;
				Request.ToPlaceId = Places[(I * 13 + Places.Num() / 2 + 1) % Places.Num()].Id;
				const double Start = FPlatformTime::Seconds(); const auto Route = Source.FindRoute(Request);
				Times.Add((FPlatformTime::Seconds() - Start) * 1000); Success[B].Add(Route.bFound); Found += Route.bFound ? 1 : 0;
			}
			Backend->SetObjectField(TEXT("warm"), Samples(Times)); Backend->SetNumberField(TEXT("found"), Found);
			Case->SetObjectField(B == 0 ? TEXT("dijkstra") : TEXT("navmesh"), Backend);
			AddInfo(FString::Printf(TEXT("mobile adapter on Windows, %s %s: cold %.2f ms, warm p50 %.2f / p95 %.2f ms; %d/24 found"), *File, B == 0 ? TEXT("Dijkstra") : TEXT("NavMesh"), Backend->GetNumberField(TEXT("cold_ms")), Percentile(Times, .5), Percentile(Times, .95), Found));
		}
		int32 Mismatches = 0; for (int32 I = 0; I < Success[0].Num(); ++I) Mismatches += Success[0][I] != Success[1][I] ? 1 : 0;
		Case->SetNumberField(TEXT("reachability_mismatches"), Mismatches);
		TestEqual(TEXT("mobile adapter preserves reachability"), Mismatches, 0);
		MobileCases.Add(MakeShared<FJsonValueObject>(Case));
	}
	Report->SetArrayField(TEXT("mobile_adapter_on_windows"), MobileCases);
	FString Json; FJsonSerializer::Serialize(Report, TJsonWriterFactory<>::Create(&Json));
	const FString Directory = FPaths::ProjectSavedDir() / TEXT("Performance"); IFileManager::Get().MakeDirectory(*Directory, true);
	TestTrue(TEXT("benchmark JSON is saved"), FFileHelper::SaveStringToFile(Json, *(Directory / TEXT("navigation-backends.json"))));
	return true;
}

#endif
