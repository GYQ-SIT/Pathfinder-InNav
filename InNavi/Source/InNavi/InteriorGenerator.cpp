// Fill out your copyright notice in the Description page of Project Settings.


#include "InteriorGenerator.h"
#include "LayoutValidation.h"
#include "InteriorRoom.h"
#include "FloorLayout.h"
#include "NavigationSearchUtils.h"
#include "RoomTypes.h"
#include "RoomTransit.h"
#include "InteriorConnectorMarker.h"
#include "BuildingGenerator.h"
#include "PolyBuilding.h"
#include "PolygonGeometryUtils.h"
#include "EngineUtils.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"
#include "Serialization/JsonReader.h"

// How close two footprints' edges/corners have to be to count as "just touching" rather than
// "overlapping" (DoFootprintsOverlap's own ToleranceUnits parameter) - a fixed WORLD distance. Most
// DoFootprintsOverlap callers work in footprint-space (pre-scale) points, so they divide this by
// Generator->GetScale() to convert it down; the one caller that already converted both footprints to
// world space first (CanPlaceConnectorOnFloor's building-vs-building check) uses it bare.
static constexpr float OverlapToleranceWorldUnits = 5.f;

static FString FindUnusedOpeningId(const TArray<FInteriorOpening>& Openings, const FString& Prefix, int32 Number)
{
	FString Id;
	do
	{
		Id = FString::Printf(TEXT("%s%02d"), *Prefix, Number++);
	}
	while (Openings.ContainsByPredicate([&Id](const FInteriorOpening& Opening) { return Opening.Id == Id; }));
	return Id;
}

AInteriorGenerator::AInteriorGenerator()
{
	PrimaryActorTick.bCanEverTick = false;
	Generator = nullptr;
}

float AInteriorGenerator::GetWallThicknessForFloor(int32 Level) const
{
	if (const FInteriorFloorInfo* FloorInfo = FloorInfoByLevel.Find(Level))
	{
		return FloorInfo->WallThickness;
	}
	return 20.f;
}

// How a level is written in an id: 03 for the third floor, B01 for B1 (so an id stays readable and unique).
static FString LevelCode(int32 Level)
{
	return Level < 0 ? FString::Printf(TEXT("B%02d"), -Level) : FString::Printf(TEXT("%02d"), Level);
}

void AInteriorGenerator::BeginPlay()
{
	Super::BeginPlay();

	// The first building generator. (Not a loop that stops after its first round: the Android compiler rejects that as a loop that runs at most once.)
	if (TActorIterator<ABuildingGenerator> It(GetWorld()); It)
	{
		Generator = *It;
		Generator->OnBuildingRemoved.AddUObject(this, &AInteriorGenerator::HandleBuildingRemoved);
	}
}

void AInteriorGenerator::HandleBuildingRemoved(const FString& BuildingId)
{
	if (LoadedBuildingId == BuildingId)
	{
		ClearLoadedInterior();
		return;
	}
	Entrances.RemoveAll([&BuildingId](const FInteriorEntrance& Door)
	{
		return Door.Kind == EInteriorEntranceKind::Link && Door.ConnectsTo == BuildingId;
	});
	RefreshMirroredEntrances();
	// The deleted ID can be used again. Remove the old links from every undo/redo snapshot now.
	for (auto& Snapshot : InteriorHistory)
	{
		FString Target;
		if (Snapshot.RemovedEntrance) Snapshot.RemovedEntrance->TryGetStringField(TEXT("connectsTo"), Target);
		if (Snapshot.EntranceOwnerId == BuildingId || Target == BuildingId)
		{
			Snapshot.EntranceOwnerId.Reset();
			Snapshot.RemovedEntrance.Reset();
		}
		TSharedPtr<FJsonObject> Data;
		FString Json;
		if (!Snapshot.Json.Read(Json) || !FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Json), Data)) continue;
		const auto Updated = Generator->WithoutRemovedBuildingLinks(Data);
		if (Updated == Data) continue;
		FString Text;
		if (FJsonSerializer::Serialize(Updated.ToSharedRef(), TJsonWriterFactory<>::Create(&Text)))
			Snapshot.Json.Set(MoveTemp(Text));
	}
}

static EInteriorOpeningType ParseOpeningType(const FString& TypeString)
{
	if (TypeString == TEXT("window")) { return EInteriorOpeningType::Window; }
	if (TypeString == TEXT("void")) { return EInteriorOpeningType::Void; }
	return EInteriorOpeningType::Door;
}

static FString OpeningTypeToString(EInteriorOpeningType Type)
{
	switch (Type)
	{
	case EInteriorOpeningType::Window: return TEXT("window");
	case EInteriorOpeningType::Void:   return TEXT("void");
	default:                           return TEXT("door");
	}
}

static EInteriorNavNodeType ParseNavNodeType(const FString& TypeString)
{
	if (TypeString == TEXT("elevator"))  { return EInteriorNavNodeType::Elevator; }
	if (TypeString == TEXT("stairs"))    { return EInteriorNavNodeType::Stairs; }
	if (TypeString == TEXT("escalator")) { return EInteriorNavNodeType::Escalator; }
	return EInteriorNavNodeType::PathNode;
}

static FString NavNodeTypeToString(EInteriorNavNodeType Type)
{
	switch (Type)
	{
	case EInteriorNavNodeType::Elevator:  return TEXT("elevator");
	case EInteriorNavNodeType::Stairs:    return TEXT("stairs");
	case EInteriorNavNodeType::Escalator: return TEXT("escalator");
	default:                              return TEXT("pathNode");
	}
}

// ---- Helper: do segments AB and CD properly cross each other? (mirrors BuildingGenerator.cpp) ----
static bool InteriorGen_SegmentsIntersect(const FVector2D& A, const FVector2D& B, const FVector2D& C, const FVector2D& D)
{
	auto Cross = [](const FVector2D& O, const FVector2D& P1, const FVector2D& P2)
	{
		return (P1.X - O.X) * (P2.Y - O.Y) - (P1.Y - O.Y) * (P2.X - O.X);
	};

	// A point within a millimetre of the other segment's line counts as on it. Without this two rooms side by side in a turned row,
	// whose edges lie on one line with a gap between them, can read as crossing when float noise tips one cross product's sign.
	auto Settle = [](float Value, float LineLength)
	{
		return FMath::Abs(Value) < 1e-3f * LineLength ? 0.f : Value;
	};
	const float LengthAB = FVector2D::Distance(A, B);
	const float LengthCD = FVector2D::Distance(C, D);
	const float d1 = Settle(Cross(C, D, A), LengthCD);
	const float d2 = Settle(Cross(C, D, B), LengthCD);
	const float d3 = Settle(Cross(A, B, C), LengthAB);
	const float d4 = Settle(Cross(A, B, D), LengthAB);

	return ((d1 > 0.f) != (d2 > 0.f)) && ((d3 > 0.f) != (d4 > 0.f));
}

// ---- Helper: does this polygon's outline cross itself? (non-adjacent edges only) ----
static bool InteriorGen_PolygonSelfIntersects(const TArray<FVector2D>& Poly)
{
	const int32 N = Poly.Num();
	for (int32 i = 0; i < N; i++)
	{
		const int32 iNext = (i + 1) % N;
		for (int32 j = i + 1; j < N; j++)
		{
			const int32 jNext = (j + 1) % N;
			if (j == iNext || jNext == i)
			{
				continue;
			}

			if (InteriorGen_SegmentsIntersect(Poly[i], Poly[iNext], Poly[j], Poly[jNext]))
			{
				return true;
			}
		}
	}
	return false;
}

// ---- Helper: even-odd ray-casting point-in-polygon test (mirrors NavPlayerController.cpp's copy -
// each file that needs this keeps its own small static copy rather than sharing one across
// translation units. Prefixed InteriorGen_ (same for the two helpers above) because Unreal's Unity
// Build occasionally groups two of these files into the same translation unit depending on how
// many .cpp files the project has - a same-named static in both then collides at compile time
// (hit this in practice once a new .cpp file shifted the Unity batching). Keep this prefix
// convention for any future per-file copy of a same-purpose helper. ----
static bool InteriorGen_IsPointInPolygon(const FVector2D& Point, const TArray<FVector2D>& Poly)
{
	bool bInside = false;
	const int32 N = Poly.Num();
	for (int32 i = 0, j = N - 1; i < N; j = i++)
	{
		const FVector2D& Pi = Poly[i];
		const FVector2D& Pj = Poly[j];
		const bool bCrosses = ((Pi.Y > Point.Y) != (Pj.Y > Point.Y)) &&
			(Point.X < (Pj.X - Pi.X) * (Point.Y - Pi.Y) / (Pj.Y - Pi.Y) + Pi.X);
		if (bCrosses)
		{
			bInside = !bInside;
		}
	}
	return bInside;
}

// ---- Helper: the point on segment AB closest to Point (mirrors InteriorFloorPlanWidget.cpp's
// InteriorGen_DistancePointToSegment2D, generalized to return the point itself, not just the distance to it -
// FindSnapOffset needs the point; InteriorGen_DistancePointToSegment2D below is now just this plus one more step) ----
static FVector2D ClosestPointOnSegment2D(const FVector2D& Point, const FVector2D& A, const FVector2D& B)
{
	const FVector2D AB = B - A;
	const float LengthSq = AB.SizeSquared();
	if (LengthSq < KINDA_SMALL_NUMBER)
	{
		return A;
	}

	const float T = FMath::Clamp(FVector2D::DotProduct(Point - A, AB) / LengthSq, 0.f, 1.f);
	return A + AB * T;
}

// ---- Helper: shortest distance from Point to segment AB ----
static float InteriorGen_DistancePointToSegment2D(const FVector2D& Point, const FVector2D& A, const FVector2D& B)
{
	return FVector2D::Distance(Point, ClosestPointOnSegment2D(Point, A, B));
}

// Between successive boundary intersections a segment stays on the same side of the outline.
static TArray<double, TInlineAllocator<8>> InteriorGen_BoundaryCuts(const FVector2D& Start, const FVector2D& End, const TArray<FVector2D>& Poly)
{
	TArray<double, TInlineAllocator<8>> Cuts{0.0, 1.0};
	const FVector2D Direction = End - Start;
	for (int32 Index = 0; Index < Poly.Num(); ++Index)
	{
		const FVector2D From = Poly[Index] - Start;
		const FVector2D Edge = Poly[(Index + 1) % Poly.Num()] - Poly[Index];
		const double Cross = FVector2D::CrossProduct(Direction, Edge);
		if (FMath::IsNearlyZero(Cross, UE_DOUBLE_SMALL_NUMBER)) continue;
		const double Along = FVector2D::CrossProduct(From, Edge) / Cross;
		const double Across = FVector2D::CrossProduct(From, Direction) / Cross;
		if (Along > 0.0 && Along < 1.0 && Across >= -UE_DOUBLE_SMALL_NUMBER && Across <= 1.0 + UE_DOUBLE_SMALL_NUMBER)
			Cuts.Add(Along);
	}
	Cuts.Sort();
	return Cuts;
}

static bool IsFootprintFullyInsidePolygon(const TArray<FVector2D>& Footprint, const TArray<FVector2D>& Poly, bool bClosed = true)
{
	const auto IsInsideOrOnBoundary = [&Poly](const FVector2D& Point)
	{
		if (InteriorGen_IsPointInPolygon(Point, Poly)) return true;
		for (int32 Index = 0; Index < Poly.Num(); ++Index)
		{
			if (InteriorGen_DistancePointToSegment2D(Point, Poly[Index], Poly[(Index + 1) % Poly.Num()]) <= 1e-5) return true;
		}
		return false;
	};
	for (const FVector2D& Point : Footprint) if (!IsInsideOrOnBoundary(Point)) return false;
	const int32 EdgeCount = bClosed ? Footprint.Num() : Footprint.Num() - 1;
	for (int32 Index = 0; Index < EdgeCount; ++Index)
	{
		const FVector2D& Start = Footprint[Index];
		const FVector2D& End = Footprint[(Index + 1) % Footprint.Num()];
		const auto Cuts = InteriorGen_BoundaryCuts(Start, End, Poly);
		for (int32 Cut = 1; Cut < Cuts.Num(); ++Cut)
		{
			if (!IsInsideOrOnBoundary(FMath::Lerp(Start, End, (Cuts[Cut - 1] + Cuts[Cut]) * 0.5))) return false;
		}
	}
	return true;
}

// ---- Helper: shortest distance between segments AB and CD - 0 if they cross (checked via
// InteriorGen_SegmentsIntersect first), otherwise the minimum is always achieved at one of the 4
// endpoint-to-opposite-segment distances (standard result for 2D segment-segment distance). Used by
// CanPlaceConnectorOnFloor to check a connector's whole footprint rectangle against wall segments,
// not just a single point. ----
static float InteriorGen_DistanceSegmentToSegment2D(const FVector2D& A, const FVector2D& B, const FVector2D& C, const FVector2D& D)
{
	if (InteriorGen_SegmentsIntersect(A, B, C, D))
	{
		return 0.f;
	}
	float MinDist = InteriorGen_DistancePointToSegment2D(A, C, D);
	MinDist = FMath::Min(MinDist, InteriorGen_DistancePointToSegment2D(B, C, D));
	MinDist = FMath::Min(MinDist, InteriorGen_DistancePointToSegment2D(C, A, B));
	MinDist = FMath::Min(MinDist, InteriorGen_DistancePointToSegment2D(D, A, B));
	return MinDist;
}

// ---- Helper: is Point genuinely inside Poly, not just sitting on (or a hair's breadth from) its
// boundary? Ray-casting alone is fragile right at the boundary - a point that's supposed to sit
// exactly on an edge (e.g. two vertices snapped together - see FindSnapOffset) isn't guaranteed to
// land at bit-identical float coordinates, and that tiny noise can flip which side the ray-cast
// thinks it's on. Anything within BoundaryDeadZone of an edge is treated as "on the boundary,
// therefore not inside" up front, before ever asking the ray-cast. BoundaryDeadZone is in
// FootprintA/FootprintB's own units, whatever those happen to be for this call - see
// DoFootprintsOverlap's own comment on why this can't be a bare constant. ----
static bool IsPointClearlyInsidePolygon(const FVector2D& Point, const TArray<FVector2D>& Poly, float BoundaryDeadZone)
{
	const int32 N = Poly.Num();
	for (int32 i = 0; i < N; i++)
	{
		if (InteriorGen_DistancePointToSegment2D(Point, Poly[i], Poly[(i + 1) % N]) < BoundaryDeadZone)
		{
			return false;
		}
	}
	return InteriorGen_IsPointInPolygon(Point, Poly);
}

// ---- Helper: do two rooms/walls' footprints overlap? Checks edge-edge crossings (catches partial
// overlaps, works for open walls too) plus containment (one shape's vertex landing fully inside the
// other's closed loop - edge crossings alone miss this when one shape sits entirely within another).
// bBClosed only matters for the edge-count/wrap-around and the containment check - an open wall has
// no interior to be "inside".
//
// ToleranceUnits is a "how close counts as touching, not overlapping" distance, in FootprintA/
// FootprintB's OWN units - most callers pass footprint-space (pre-scale) points, in which case this
// should be a small WORLD distance divided by Generator->GetScale() (not a bare constant - a
// footprint-unit value calibrated for the test fixture's own Scale~10 reads as 10x too generous for a
// database-loaded building's Scale~100, which is exactly what let two connectors' footprints overlap
// without being caught - see project memory), but at least one caller (CanPlaceConnectorOnFloor's
// building-vs-building check) already converts both footprints to world space first, and should pass
// a bare world distance instead. ----
static bool DoFootprintsOverlap(const TArray<FVector2D>& FootprintA, bool bAClosed, const TArray<FVector2D>& FootprintB, bool bBClosed, float ToleranceUnits)
{
	const int32 NumA = FootprintA.Num();
	const int32 NumB = FootprintB.Num();
	if (NumA < 2 || NumB < 2)
	{
		return false;
	}

	const int32 NumEdgesA = bAClosed ? NumA : NumA - 1;
	const int32 NumEdgesB = bBClosed ? NumB : NumB - 1;
	const bool bBothClosed = bAClosed && bBClosed && NumA >= 3 && NumB >= 3;
	const bool bSameWinding = bBothClosed && ((PolygonSignedArea(FootprintA) > 0.f) == (PolygonSignedArea(FootprintB) > 0.f));

	// Deliberately no "near miss" tolerance here (an earlier version had one, to catch a drag
	// jumping several footprint units in one frame and grazing a corner without a clean crossing) -
	// snapping (see FindSnapOffset) intentionally lands two vertices exactly on top of each other,
	// and any tolerance greater than zero would flag that legitimate touch as an overlap. The vertex-
	// containment check below (which checks every point, not just one) turned out to be what that
	// original bug actually needed.
	//
	// When two edges share an endpoint (the normal result of snapping two shapes' corners together),
	// InteriorGen_SegmentsIntersect's strict cross-product signs can misfire: one of its four cross products is
	// exactly zero because it's evaluated at that shared point, and zero doesn't cleanly fall on
	// either side of ">0" - depending on the angle, that can spuriously read as "crossing" even
	// though the edges only touch at the one shared corner. So a shared endpoint is checked for and
	// excluded up front, the same way the containment check below treats it as boundary, not inside.
	auto NearlySamePoint = [ToleranceUnits](const FVector2D& P, const FVector2D& Q)
	{
		return FVector2D::DistSquared(P, Q) < ToleranceUnits * ToleranceUnits;
	};

	for (int32 i = 0; i < NumEdgesA; i++)
	{
		const FVector2D& A0 = FootprintA[i];
		const FVector2D& A1 = FootprintA[(i + 1) % NumA];
		const FVector2D EdgeDirection = (A1 - A0).GetSafeNormal();
		const double EdgeLength = FVector2D::DotProduct(A1 - A0, EdgeDirection);
		for (int32 j = 0; j < NumEdgesB; j++)
		{
			const FVector2D& B0 = FootprintB[j];
			const FVector2D& B1 = FootprintB[(j + 1) % NumB];

			// Two edges that run along each other, within the tolerance, are one shared wall (PAT-194): the neighbours' walls drawn a hair apart, or at a
			// hair's angle (imported outlines are never exactly straight), must not read as crossing. Either edge may be the short one.
			const auto DistanceToLine = [](const FVector2D& P, const FVector2D& L0, const FVector2D& L1)
			{
				const FVector2D Direction = (L1 - L0).GetSafeNormal();
				return FMath::Abs(FVector2D::CrossProduct(Direction, P - L0));
			};
			const bool bAlongEachOther = (bBothClosed || (!bAClosed && !bBClosed)) &&
				((DistanceToLine(B0, A0, A1) <= ToleranceUnits && DistanceToLine(B1, A0, A1) <= ToleranceUnits) ||
				 (DistanceToLine(A0, B0, B1) <= ToleranceUnits && DistanceToLine(A1, B0, B1) <= ToleranceUnits));

			const bool bSharesEndpoint = NearlySamePoint(A0, B0) || NearlySamePoint(A0, B1) || NearlySamePoint(A1, B0) || NearlySamePoint(A1, B1);
			// A wall that ends ON a room's wall only touches it (PAT-195: a partition runs from one wall of the room to another). Crossing it does not.
			const auto EndsOnEdge = [ToleranceUnits](const FVector2D& W0, const FVector2D& W1, const FVector2D& E0, const FVector2D& E1)
			{
				return InteriorGen_DistancePointToSegment2D(W0, E0, E1) <= ToleranceUnits || InteriorGen_DistancePointToSegment2D(W1, E0, E1) <= ToleranceUnits;
			};
			const bool bWallEndTouches = (bAClosed != bBClosed) && (bAClosed ? EndsOnEdge(B0, B1, A0, A1) : EndsOnEdge(A0, A1, B0, B1));
			if (!bSharesEndpoint && !bAlongEachOther && !bWallEndTouches && InteriorGen_SegmentsIntersect(A0, A1, B0, B1))
			{
				return true;
			}

			// Collinear boundaries overlap when both closed polygons extend into the same side.
			// This catches stacked rooms while still allowing adjacent rooms to share a wall.
			if (bAlongEachOther)
			{
				const double Start = FVector2D::DotProduct(B0 - A0, EdgeDirection);
				const double End = FVector2D::DotProduct(B1 - A0, EdgeDirection);
				const double SharedLength = FMath::Min(EdgeLength, FMath::Max(Start, End)) - FMath::Max(0.0, FMath::Min(Start, End));
				if (SharedLength > ToleranceUnits && (!bBothClosed || ((End > Start) == bSameWinding)))
				{
					return true;
				}
			}
		}
	}

	// A wall (an open path) inside a closed room is a partition (PAT-195): it is no overlap, however it lies inside, and the wall's own points inside
	// the room are fine too. A wall that crosses the room's boundary has been caught by the edge crossing test above. Only two closed shapes can lie
	// inside one another.
	// Checks every point, not just one representative point - a vertex of one room can land inside the other without any edge crossing.
	if (bAClosed && bBClosed)
	{
		for (const FVector2D& Point : FootprintB)
		{
			if (IsPointClearlyInsidePolygon(Point, FootprintA, ToleranceUnits))
			{
				return true;
			}
		}
		for (const FVector2D& Point : FootprintA)
		{
			if (IsPointClearlyInsidePolygon(Point, FootprintB, ToleranceUnits))
			{
				return true;
			}
		}
	}

	return false;
}

bool AInteriorGenerator::ReadReferenceImageOfFloor(const FJsonObject& FloorObject, FInteriorReferenceImage& Out)
{
	const TSharedPtr<FJsonObject>* ReferenceObject = nullptr;
	if (!FloorObject.TryGetObjectField(TEXT("referenceImage"), ReferenceObject) || !ReferenceObject->IsValid()) return false;
	FInteriorReferenceImage Image;
	double WidthValue = 0, OpacityValue = 0.5;
	const TArray<TSharedPtr<FJsonValue>>* CenterValues = nullptr;
	(*ReferenceObject)->TryGetStringField(TEXT("path"), Image.Path);
	(*ReferenceObject)->TryGetNumberField(TEXT("width"), WidthValue);
	(*ReferenceObject)->TryGetNumberField(TEXT("opacity"), OpacityValue);
	(*ReferenceObject)->TryGetBoolField(TEXT("visible"), Image.bVisible);
	// "crop": [left, top, right, bottom], fractions of the whole picture; absent = none.
	const TArray<TSharedPtr<FJsonValue>>* CropValues = nullptr;
	if ((*ReferenceObject)->TryGetArrayField(TEXT("crop"), CropValues) && CropValues->Num() >= 4)
	{
		Image.CropLeft = static_cast<float>((*CropValues)[0]->AsNumber());
		Image.CropTop = static_cast<float>((*CropValues)[1]->AsNumber());
		Image.CropRight = static_cast<float>((*CropValues)[2]->AsNumber());
		Image.CropBottom = static_cast<float>((*CropValues)[3]->AsNumber());
	}
	if ((*ReferenceObject)->TryGetArrayField(TEXT("center"), CenterValues) && CenterValues->Num() >= 2)
	{
		Image.Center = FVector2D((*CenterValues)[0]->AsNumber(), (*CenterValues)[1]->AsNumber());
	}
	Image.Width = static_cast<float>(WidthValue);
	Image.Opacity = static_cast<float>(OpacityValue);
	if (!InteriorReferenceImage::Normalize(Image)) return false;
	Out = Image;
	return true;
}

int32 AInteriorGenerator::LoadInteriorForBuilding(const FString& BuildingId)
{
	TGuardValue<bool> LoadingGuard(bLoadingInterior, true);
	if (!Generator)
	{
		UE_LOG(LogTemp, Error, TEXT("LoadInteriorForBuilding: no BuildingGenerator found in the level"));
		return -1;
	}

	APolyBuilding* Building = Generator->FindBuildingById(BuildingId);
	if (!Building)
	{
		UE_LOG(LogTemp, Error, TEXT("LoadInteriorForBuilding: no building with id '%s'"), *BuildingId);
		return -1;
	}

	ClearLoadedInterior();

	LoadedBuildingId = BuildingId;

	const TSharedPtr<FJsonObject> InteriorData = Generator->GetInteriorDataForBuilding(BuildingId);

	// The doors in the outer wall, if the file has any, and the neighbours' doors that show here.
	Entrances = InteriorEntrances::ReadAll(InteriorData);
	RefreshMirroredEntrances();

	const TArray<TSharedPtr<FJsonValue>>* FloorsArray = nullptr;
	if (!InteriorData.IsValid() || !InteriorData->TryGetArrayField(TEXT("floors"), FloorsArray) || FloorsArray->IsEmpty())
	{
		// No interior data yet for this building in the current project - not an error, start blank.
		// Pre-fill one empty floor slot per floor the exterior shell already claims to have, so a
		// later AddFloor continues on from there instead of shrinking the shell back down to 1 floor.
		const int32 ExistingFloorCount = FMath::Max(1, Building->GetFloorCount());
		for (const int32 Level : Building->GetLevels())
		{
			FloorInfoByLevel.Add(Level, FInteriorFloorInfo());
			RoomsByFloor.Add(Level, FInteriorRoomList());
		}

		ActiveFloor = GetOpeningLevel();
		SetActiveFloor(ActiveFloor);

		UE_LOG(LogTemp, Warning, TEXT("No interior data yet for %s - starting blank with %d floor(s) matching the exterior"), *BuildingId, ExistingFloorCount);

		// Start a fresh Undo/Redo history for this building.
		if (!bIsRestoringHistory)
		{
			ClearHistory();
			RecordHistorySnapshot();
		}

		return 0;
	}

	const float Scale = Generator->GetScale();
	const FVector2D BuildingOffset = Building->BuildingOffset;
	int32 SpawnedCount = 0;
	// The floors of the shell, widened below to cover every floor the file has (an older file could have floors above its shell).
	int32 ShellFirstLevel = Building->GetFirstLevel();
	int32 ShellLastLevel = Building->GetLastLevel();

	for (const TSharedPtr<FJsonValue>& FloorValue : *FloorsArray)
	{
		const TSharedPtr<FJsonObject> FloorObject = FloorValue->AsObject();
		if (!FloorObject.IsValid())
		{
			continue;
		}

		double LevelValue = 1;
		FloorObject->TryGetNumberField(TEXT("level"), LevelValue);
		if (!FMath::IsFinite(LevelValue) || LevelValue != FMath::FloorToDouble(LevelValue) || !LayoutValidation::IsValidLevel(static_cast<int32>(LevelValue)))
		{
			continue;
		}
		const int32 Level = static_cast<int32>(LevelValue);
		if (LayoutValidation::LevelIndex(Level) < LayoutValidation::LevelIndex(ShellFirstLevel)) ShellFirstLevel = Level;
		if (LayoutValidation::LevelIndex(Level) > LayoutValidation::LevelIndex(ShellLastLevel)) ShellLastLevel = Level;

		float WallHeight = 280.f;
		FloorObject->TryGetNumberField(TEXT("wallHeight"), WallHeight);

		float WallThickness = 20.f;
		FloorObject->TryGetNumberField(TEXT("wallThickness"), WallThickness);

		bool bOpenFloor = false;
		FloorObject->TryGetBoolField(TEXT("open"), bOpenFloor);
		FString FloorName;
		FloorObject->TryGetStringField(TEXT("name"), FloorName);
		FloorInfoByLevel.Add(Level, FInteriorFloorInfo{ WallHeight, WallThickness, FloorName.TrimStartAndEnd().Left(40), bOpenFloor });
		Building->SetLevelOpen(Level, bOpenFloor);

		const float FloorBaseZ = Building->GetLevelBaseZ(Level);

		const TArray<TSharedPtr<FJsonValue>>* RoomsArray;
		if (FloorObject->TryGetArrayField(TEXT("rooms"), RoomsArray))
		{
			for (const TSharedPtr<FJsonValue>& RoomValue : *RoomsArray)
			{
				const TSharedPtr<FJsonObject> RoomObject = RoomValue->AsObject();
				if (!RoomObject.IsValid())
				{
					continue;
				}

				const FString RoomId = RoomObject->GetStringField(TEXT("id"));
				const FString RoomName = RoomObject->GetStringField(TEXT("name"));

				FString AccessString = TEXT("public");
				RoomObject->TryGetStringField(TEXT("access"), AccessString);
				const bool bIsPublic = AccessString != TEXT("private");

				bool bRequiresKey = false;
				RoomObject->TryGetBoolField(TEXT("requireKey"), bRequiresKey);

				// Absent means "closed" - keeps older saved interiors (no "closed" field at all,
				// from before standalone walls existed) loading as ordinary closed rooms.
				bool bClosedLoop = true;
				RoomObject->TryGetBoolField(TEXT("closed"), bClosedLoop);

				const TArray<TSharedPtr<FJsonValue>>* FootprintArray;
				if (!RoomObject->TryGetArrayField(TEXT("footprint"), FootprintArray))
				{
					UE_LOG(LogTemp, Warning, TEXT("Room %s has no footprint"), *RoomId);
					continue;
				}

				TArray<FVector2D> Footprint;
				for (const TSharedPtr<FJsonValue>& PointValue : *FootprintArray)
				{
					const TArray<TSharedPtr<FJsonValue>>* Pair;
					if (PointValue->TryGetArray(Pair) && Pair->Num() >= 2)
					{
						Footprint.Add(FVector2D((*Pair)[0]->AsNumber(), (*Pair)[1]->AsNumber()));
					}
				}

				TArray<FInteriorOpening> Openings;
				const TArray<TSharedPtr<FJsonValue>>* OpeningsArray;
				if (RoomObject->TryGetArrayField(TEXT("openings"), OpeningsArray))
				{
					for (const TSharedPtr<FJsonValue>& OpeningValue : *OpeningsArray)
					{
						const TSharedPtr<FJsonObject> OpeningObject = OpeningValue->AsObject();
						if (!OpeningObject.IsValid())
						{
							continue;
						}

						FInteriorOpening Opening;
						Opening.Id = OpeningObject->GetStringField(TEXT("id"));

						FString TypeString;
						OpeningObject->TryGetStringField(TEXT("type"), TypeString);
						Opening.Type = ParseOpeningType(TypeString);

						OpeningObject->TryGetNumberField(TEXT("edgeIndex"), Opening.EdgeIndex);
						OpeningObject->TryGetNumberField(TEXT("offset"), Opening.Offset);
						OpeningObject->TryGetNumberField(TEXT("width"), Opening.Width);
						OpeningObject->TryGetNumberField(TEXT("height"), Opening.Height);
						OpeningObject->TryGetNumberField(TEXT("sillHeight"), Opening.SillHeight);
						OpeningObject->TryGetStringField(TEXT("inputId"), Opening.InputId);
						OpeningObject->TryGetStringField(TEXT("connectsTo"), Opening.ConnectsTo);
						// Retain legacy outside exits so older projects remain routable without reauthoring doors.

						Openings.Add(Opening);
					}
					// Older edits could save several openings with the same ID. Keep the first and give
					// each later opening its own ID without colliding with any ID already in the file.
					TSet<FString> SeenOpeningIds;
					for (FInteriorOpening& Opening : Openings)
					{
						if (SeenOpeningIds.Contains(Opening.Id))
						{
							Opening.Id = FindUnusedOpeningId(Openings, Opening.Id + TEXT("-"), 2);
						}
						SeenOpeningIds.Add(Opening.Id);
					}
				}

				if (!GetWorld())
				{
					continue;
				}

				AInteriorRoom* Room = GetWorld()->SpawnActor<AInteriorRoom>(FVector::ZeroVector, FRotator::ZeroRotator);
				if (Room)
				{
					Room->SetTypeColourShown(bRoomColoursVisible);
					Room->RoomId = RoomId;
					RoomObject->TryGetStringField(TEXT("navigationId"), Room->NavigationId);
					Room->RoomName = RoomName;
					const TArray<TSharedPtr<FJsonValue>>* TagValues;
					if (RoomObject->TryGetArrayField(TEXT("tags"), TagValues))
					{
						TArray<FString> LoadedTags;
						for (const TSharedPtr<FJsonValue>& Tag : *TagValues)
						{
							FString Text;
							if (Tag.IsValid() && Tag->TryGetString(Text)) LoadedTags.Add(Text);
						}
						Room->RoomTags = NavigationSearch::NormalizeTags(LoadedTags);
					}
					FString LoadedType;
					RoomObject->TryGetStringField(TEXT("roomType"), LoadedType);
					Room->RoomType = RoomTypes::Normalize(LoadedType);
					Room->FloorLevel = Level;
					Room->bIsPublic = bIsPublic;
					Room->bRequiresKey = bRequiresKey;
					Room->TransitPolicy = RoomTransit::Read(RoomObject);
					Room->BuildWalls(Footprint, Scale, BuildingOffset, FloorBaseZ, WallHeight, WallThickness, Openings, bClosedLoop);

					RoomsByFloor.FindOrAdd(Level).Rooms.Add(Room);
					UsedRoomIds.Add(RoomId);
					SpawnedCount++;
				}
			}
		}

		// One that cannot be kept (no path, no width) is left out rather than failing the floor.
		FInteriorReferenceImage LoadedImage;
		if (ReadReferenceImageOfFloor(*FloorObject, LoadedImage)) ReferenceImages.Add(Level, LoadedImage);

		const TArray<TSharedPtr<FJsonValue>>* UtilitiesArray = nullptr;
		if (FloorObject->TryGetArrayField(TEXT("utilities"), UtilitiesArray))
		{
			for (const TSharedPtr<FJsonValue>& UtilityValue : *UtilitiesArray)
			{
				const TSharedPtr<FJsonObject> UtilityObject = UtilityValue.IsValid() ? UtilityValue->AsObject() : nullptr;
				const TArray<TSharedPtr<FJsonValue>>* PositionValues = nullptr;
				if (!UtilityObject.IsValid() || !UtilityObject->TryGetArrayField(TEXT("position"), PositionValues) || PositionValues->Num() < 2) continue;
				FInteriorUtility Utility;
				UtilityObject->TryGetStringField(TEXT("id"), Utility.Id);
				FString TypeText, NameText;
				UtilityObject->TryGetStringField(TEXT("type"), TypeText);
				UtilityObject->TryGetStringField(TEXT("name"), NameText);
				Utility.Type = InteriorUtilityTypes::Normalize(TypeText);
				Utility.Name = NameText.TrimStartAndEnd().Left(InteriorUtilityTypes::MaxNameLength);
				Utility.Level = Level;
				Utility.Position = FVector2D((*PositionValues)[0]->AsNumber(), (*PositionValues)[1]->AsNumber());
				if (!FMath::IsFinite(Utility.Position.X) || !FMath::IsFinite(Utility.Position.Y)) continue;
				// An id that is missing or taken is replaced, so every point can be told apart.
				const auto IdTaken = [this](const FString& Id) { return Utilities.ContainsByPredicate([&Id](const FInteriorUtility& Other) { return Other.Id == Id; }); };
				if (Utility.Id.IsEmpty() || IdTaken(Utility.Id))
				{
					int32 Number = Utilities.Num() + 1;
					while (IdTaken(FString::Printf(TEXT("util-%d"), Number))) ++Number;
					Utility.Id = FString::Printf(TEXT("util-%d"), Number);
				}
				Utilities.Add(MoveTemp(Utility));
			}
		}

		const TArray<TSharedPtr<FJsonValue>>* NavNodesArray;
		if (FloorObject->TryGetArrayField(TEXT("navNodes"), NavNodesArray))
		{
			for (const TSharedPtr<FJsonValue>& NodeValue : *NavNodesArray)
			{
				const TSharedPtr<FJsonObject> NodeObject = NodeValue->AsObject();
				if (!NodeObject.IsValid())
				{
					continue;
				}

				FInteriorNavNode Node;
				Node.Id = NodeObject->GetStringField(TEXT("id"));
				FString TypeString;
				NodeObject->TryGetStringField(TEXT("type"), TypeString);
				Node.Type = ParseNavNodeType(TypeString);
				Node.Level = Level;
				NodeObject->TryGetStringField(TEXT("connectorGroupId"), Node.ConnectorGroupId);

				const TArray<TSharedPtr<FJsonValue>>* PositionArray;
				if (NodeObject->TryGetArrayField(TEXT("position"), PositionArray) && PositionArray->Num() >= 2)
				{
					Node.Position = FVector2D((*PositionArray)[0]->AsNumber(), (*PositionArray)[1]->AsNumber());
				}

				NodeObject->TryGetNumberField(TEXT("rotationDegrees"), Node.RotationDegrees);
				if (!NodeObject->TryGetNumberField(TEXT("sizeScale"), Node.SizeScale))
				{
					Node.SizeScale = 1.f;
				}

				const TArray<TSharedPtr<FJsonValue>>* ConnectsFloorsArray;
				if (NodeObject->TryGetArrayField(TEXT("connectsFloors"), ConnectsFloorsArray))
				{
					for (const TSharedPtr<FJsonValue>& FloorNum : *ConnectsFloorsArray)
					{
						double ServedFloor = 0;
						if (FloorNum && FloorNum->TryGetNumber(ServedFloor) && ServedFloor == FMath::FloorToDouble(ServedFloor)
							&& LayoutValidation::IsValidLevel(static_cast<int32>(ServedFloor)))
						{
							Node.ConnectsFloors.Add(static_cast<int32>(ServedFloor));
						}
					}
				}

				NavNodes.Add(Node);
			}
		}
	}

	// A group is one connector, with one node on each floor it reaches, and each floor's node stands where it was put (see MoveConnectorNode):
	// positions do not tell connectors apart. Older projects could contain separate shafts with the same group ID; those are told apart by what
	// cannot be one connector: two nodes of the group on the same floor, or of different types. The later one becomes a group of its own.
	struct FShaft { EInteriorNavNodeType Type; TSet<int32> Levels; FString GroupId; FVector2D Position; };
	TMap<FString, TArray<FShaft>> ShaftsByGroup;
	for (int32 Index = 0; Index < NavNodes.Num(); ++Index)
	{
		auto& Node = NavNodes[Index];
		if (!Node.ConnectorGroupId.IsEmpty() && Node.Type != EInteriorNavNodeType::PathNode)
		{
			TArray<FShaft>& Shafts = ShaftsByGroup.FindOrAdd(Node.ConnectorGroupId);
			// The shaft this floor can belong to: the same type and not yet on this floor. Of several, the one whose last floor stood where this
			// one does (older projects kept every floor of a shaft in one column), else the first.
			FShaft* Shaft = nullptr;
			for (FShaft& Candidate : Shafts)
			{
				if (Candidate.Type != Node.Type || Candidate.Levels.Contains(Node.Level))
				{
					continue;
				}
				if (!Shaft || Candidate.Position.Equals(Node.Position, 0.01))
				{
					Shaft = &Candidate;
					if (Candidate.Position.Equals(Node.Position, 0.01))
					{
						break;
					}
				}
			}
			if (Shaft)
			{
				Shaft->Levels.Add(Node.Level);
				Shaft->Position = Node.Position;
				if (Node.ConnectorGroupId != Shaft->GroupId)
				{
					Node.ConnectorGroupId = Shaft->GroupId;
					Node.Id = FString::Printf(TEXT("%s-F%s"), *Shaft->GroupId, *LevelCode(Node.Level));
				}
			}
			else
			{
				const FString OriginalGroup = Node.ConnectorGroupId;
				if (!Shafts.IsEmpty())
				{
					Node.ConnectorGroupId = LoadedBuildingId + TEXT("-NAV-") + FGuid::NewGuid().ToString(EGuidFormats::Digits);
					Node.Id = FString::Printf(TEXT("%s-F%s"), *Node.ConnectorGroupId, *LevelCode(Node.Level));
				}
				Shafts.Add({ Node.Type, { Node.Level }, Node.ConnectorGroupId, Node.Position });
			}
		}
		SpawnConnectorMarker(Node, Building);
	}

	// The saved shell includes unauthored floors. Expand it if a legacy save placed a floor above it.
	if (Building->GetFirstLevel() != ShellFirstLevel || Building->GetLastLevel() != ShellLastLevel)
	{
		Building->SetLevelRange(ShellFirstLevel, ShellLastLevel);
		RefreshMirroredEntrances();
	}

	ActiveFloor = GetOpeningLevel();
	SetActiveFloor(ActiveFloor);

	UE_LOG(LogTemp, Warning, TEXT("Loaded interior for %s: %d floors, %d rooms"), *BuildingId, FloorInfoByLevel.Num(), SpawnedCount);

	// Start a fresh Undo/Redo history for this building.
	if (!bIsRestoringHistory)
	{
		ClearHistory();
		RecordHistorySnapshot();
	}

	return SpawnedCount;
}

void AInteriorGenerator::ClearLoadedInterior()
{
	++RoomSearchRevision;
	for (auto& Pair : RoomsByFloor)
	{
		for (AInteriorRoom* Room : Pair.Value.Rooms)
		{
			if (Room)
			{
				Room->Destroy();
			}
		}
	}
	RoomsByFloor.Empty();
	for (FInteriorNavNode& Node : NavNodes)
	{
		if (Node.MarkerActor)
		{
			Node.MarkerActor->Destroy();
		}
	}
	NavNodes.Empty();
	Utilities.Empty();
	ReferenceImages.Empty();
	Entrances.Empty();
	AllEntrances.Empty();
	FloorInfoByLevel.Empty();
	UsedRoomIds.Empty();
	LoadedBuildingId.Empty();
	ActiveFloor = 1;
}

TArray<int32> AInteriorGenerator::GetFloorLevels() const
{
	TArray<int32> Levels;
	FloorInfoByLevel.GetKeys(Levels);
	Levels.Sort();
	return Levels;
}

void AInteriorGenerator::SetActiveFloor(int32 Level)
{
	if (FloorInfoByLevel.Num() == 0)
	{
		UE_LOG(LogTemp, Warning, TEXT("SetActiveFloor: no building interior is currently loaded"));
		return;
	}

	// The level asked for, or else the floor nearest to it by height (the levels have a gap where level 0 would be, and may not reach the level asked for).
	int32 ClampedLevel = 0;
	int32 BestDistance = TNumericLimits<int32>::Max();
	const int32 AskedIndex = LayoutValidation::LevelIndex(Level == 0 ? 1 : Level);
	for (const auto& Pair : FloorInfoByLevel)
	{
		const int32 Distance = FMath::Abs(LayoutValidation::LevelIndex(Pair.Key) - AskedIndex);
		if (Distance < BestDistance || (Distance == BestDistance && Pair.Key < ClampedLevel))
		{
			BestDistance = Distance;
			ClampedLevel = Pair.Key;
		}
	}
	if (ClampedLevel != Level)
	{
		UE_LOG(LogTemp, Warning, TEXT("SetActiveFloor: %d is not a floor of this building, using %d"), Level, ClampedLevel);
	}

	ActiveFloor = ClampedLevel;

	for (auto& Pair : RoomsByFloor)
	{
		const bool bVisible = (Pair.Key == ActiveFloor);
		for (AInteriorRoom* Room : Pair.Value.Rooms)
		{
			if (Room)
			{
				Room->SetActorHiddenInGame(!bVisible);
				Room->SetActorEnableCollision(bVisible);
			}
		}
	}

	for (const FInteriorNavNode& Node : NavNodes)
	{
		if (Node.MarkerActor)
		{
			const bool bVisible = (Node.Level == ActiveFloor);
			Node.MarkerActor->SetActorHiddenInGame(!bVisible);
			Node.MarkerActor->SetActorEnableCollision(bVisible);
		}
	}
}

int32 AInteriorGenerator::GetOpeningLevel() const
{
	const APolyBuilding* Building = (!LoadedBuildingId.IsEmpty() && Generator) ? Generator->FindBuildingById(LoadedBuildingId) : nullptr;
	return Building ? Building->GetNearestGroundLevel() : 1;
}

bool AInteriorGenerator::SetLevelRange(int32 NewFirstLevel, int32 NewLastLevel)
{
	APolyBuilding* Building = (!LoadedBuildingId.IsEmpty() && Generator) ? Generator->FindBuildingById(LoadedBuildingId) : nullptr;
	if (!Building)
	{
		UE_LOG(LogTemp, Error, TEXT("SetLevelRange: no building interior currently loaded"));
		return false;
	}
	if (!LayoutValidation::IsValidLevel(NewFirstLevel) || !LayoutValidation::IsValidLevel(NewLastLevel))
	{
		UE_LOG(LogTemp, Warning, TEXT("SetLevelRange: %d to %d is not a range of floors (levels go from B%d to %d, with no 0)"), NewFirstLevel, NewLastLevel,
			LayoutValidation::MaxBasementFloors, LayoutValidation::MaxBuildingFloors);
		return false;
	}
	if (LayoutValidation::LevelIndex(NewLastLevel) < LayoutValidation::LevelIndex(NewFirstLevel))
	{
		NewLastLevel = NewFirstLevel;
	}
	if (LayoutValidation::LevelSpan(NewFirstLevel, NewLastLevel) > LayoutValidation::MaxBuildingFloors)
	{
		UE_LOG(LogTemp, Warning, TEXT("SetLevelRange: a building has at most %d floors"), LayoutValidation::MaxBuildingFloors);
		return false;
	}
	if (NewFirstLevel == Building->GetFirstLevel() && NewLastLevel == Building->GetLastLevel())
	{
		return true;
	}

	const int32 OldFirstLevel = Building->GetFirstLevel();
	const int32 OldLastLevel = Building->GetLastLevel();
	const auto InRange = [NewFirstLevel, NewLastLevel](int32 Level)
	{
		const int32 Index = LayoutValidation::LevelIndex(Level);
		return Index >= LayoutValidation::LevelIndex(NewFirstLevel) && Index <= LayoutValidation::LevelIndex(NewLastLevel);
	};

	// The floors that go, with their rooms and walls.
	TArray<int32> Removed;
	for (const auto& Pair : FloorInfoByLevel)
	{
		if (!InRange(Pair.Key))
		{
			Removed.Add(Pair.Key);
		}
	}
	for (const int32 Level : Removed)
	{
		if (FInteriorRoomList* RemovedRooms = RoomsByFloor.Find(Level))
		{
			for (AInteriorRoom* Room : RemovedRooms->Rooms)
			{
				if (Room)
				{
					Room->Destroy();
				}
			}
		}
		RoomsByFloor.Remove(Level);
		FloorInfoByLevel.Remove(Level);
		ReferenceImages.Remove(Level);
	}

	// Connectors and doors in the outer wall go with their floor: those on a removed floor are removed, and a connector that reached a removed
	// floor no longer reaches it.
	for (int32 Index = NavNodes.Num() - 1; Index >= 0; --Index)
	{
		FInteriorNavNode& Node = NavNodes[Index];
		if (!InRange(Node.Level))
		{
			if (Node.MarkerActor)
			{
				Node.MarkerActor->Destroy();
			}
			NavNodes.RemoveAt(Index);
			continue;
		}
		Node.ConnectsFloors.RemoveAll([&InRange](int32 Level) { return !InRange(Level); });
	}
	Entrances.RemoveAll([&InRange](const FInteriorEntrance& Entrance) { return !InRange(Entrance.Level); });
	Utilities.RemoveAll([&InRange](const FInteriorUtility& Utility) { return !InRange(Utility.Level); });

	// The floors that come: empty, with the wall height and thickness of the nearest floor that is there.
	for (int32 Step = 0, Count = LayoutValidation::LevelSpan(NewFirstLevel, NewLastLevel); Step < Count; ++Step)
	{
		const int32 Level = LayoutValidation::LevelAfter(NewFirstLevel, Step);
		const int32 LevelPosition = LayoutValidation::LevelIndex(Level);
		const bool bWasInTheBuilding = LevelPosition >= LayoutValidation::LevelIndex(OldFirstLevel) && LevelPosition <= LayoutValidation::LevelIndex(OldLastLevel);
		if (bWasInTheBuilding || FloorInfoByLevel.Contains(Level))
		{
			// A floor the building already had stays as it was: an unauthored floor of an older project has no entry and is not given one.
			continue;
		}
		FInteriorFloorInfo NewFloorInfo;
		int32 BestDistance = TNumericLimits<int32>::Max();
		for (const auto& Pair : FloorInfoByLevel)
		{
			const int32 Distance = FMath::Abs(LayoutValidation::LevelIndex(Pair.Key) - LayoutValidation::LevelIndex(Level));
			if (Distance < BestDistance)
			{
				BestDistance = Distance;
				NewFloorInfo = Pair.Value;
			}
		}
		FloorInfoByLevel.Add(Level, NewFloorInfo);
		RoomsByFloor.Add(Level, FInteriorRoomList());
	}

	// The exterior shell follows: the floors the interior has are the source of truth for how tall it is and where it starts.
	Building->SetLevelRange(NewFirstLevel, NewLastLevel);
	RefreshMirroredEntrances();
	SetActiveFloor(ActiveFloor);

	UE_LOG(LogTemp, Warning, TEXT("%s now has the floors %s to %s (%d removed)"), *LoadedBuildingId, *LayoutValidation::LevelLabel(NewFirstLevel),
		*LayoutValidation::LevelLabel(NewLastLevel), Removed.Num());
	RecordHistorySnapshot();
	return true;
}

int32 AInteriorGenerator::AddFloor()
{
	APolyBuilding* Building = (!LoadedBuildingId.IsEmpty() && Generator) ? Generator->FindBuildingById(LoadedBuildingId) : nullptr;
	if (!Building)
	{
		UE_LOG(LogTemp, Error, TEXT("AddFloor: no building interior currently loaded"));
		return 0;
	}
	const int32 NewLevel = LayoutValidation::LevelAfter(Building->GetLastLevel(), 1);
	if (!LayoutValidation::IsValidLevel(NewLevel) || Building->GetFloorCount() >= LayoutValidation::MaxBuildingFloors)
	{
		UE_LOG(LogTemp, Warning, TEXT("AddFloor: building '%s' is at the floor limit"), *LoadedBuildingId);
		return 0;
	}
	if (!SetLevelRange(Building->GetFirstLevel(), NewLevel))
	{
		return 0;
	}
	SetActiveFloor(NewLevel);
	return NewLevel;
}

int32 AInteriorGenerator::AddFloorBelow()
{
	APolyBuilding* Building = (!LoadedBuildingId.IsEmpty() && Generator) ? Generator->FindBuildingById(LoadedBuildingId) : nullptr;
	if (!Building)
	{
		UE_LOG(LogTemp, Error, TEXT("AddFloorBelow: no building interior currently loaded"));
		return 0;
	}
	const int32 NewLevel = LayoutValidation::LevelAfter(Building->GetFirstLevel(), -1);
	if (!LayoutValidation::IsValidLevel(NewLevel) || Building->GetFloorCount() >= LayoutValidation::MaxBuildingFloors)
	{
		UE_LOG(LogTemp, Warning, TEXT("AddFloorBelow: building '%s' is at the basement limit"), *LoadedBuildingId);
		return 0;
	}
	if (!SetLevelRange(NewLevel, Building->GetLastLevel()))
	{
		return 0;
	}
	SetActiveFloor(NewLevel);
	return NewLevel;
}

bool AInteriorGenerator::RemoveFloor(int32 Level)
{
	if (!FloorInfoByLevel.Contains(Level))
	{
		UE_LOG(LogTemp, Error, TEXT("RemoveFloor: floor %d doesn't exist"), Level);
		return false;
	}

	if (FloorInfoByLevel.Num() <= 1)
	{
		UE_LOG(LogTemp, Error, TEXT("RemoveFloor: can't remove the last remaining floor"));
		return false;
	}

	APolyBuilding* Building = Generator ? Generator->FindBuildingById(LoadedBuildingId) : nullptr;
	if (!Building)
	{
		UE_LOG(LogTemp, Error, TEXT("RemoveFloor: building '%s' no longer exists"), *LoadedBuildingId);
		return false;
	}

	// Only an end floor can go: the floors keep their numbers.
	if (Level == Building->GetLastLevel())
	{
		return SetLevelRange(Building->GetFirstLevel(), LayoutValidation::LevelAfter(Level, -1));
	}
	if (Level == Building->GetFirstLevel())
	{
		return SetLevelRange(LayoutValidation::LevelAfter(Level, 1), Building->GetLastLevel());
	}
	UE_LOG(LogTemp, Warning, TEXT("RemoveFloor: floor %d is in the middle of the building, and only the highest or the lowest floor can be removed"), Level);
	return false;
}

FString AInteriorGenerator::PeekNextRoomId() const
{
	if (LoadedBuildingId.IsEmpty())
	{
		return FString();
	}

	// The display ID only has to be unique among current rooms and walls. New rooms also
	// carry a permanent navigation ID so reusing a display ID can't retarget a bookmark.
	for (int32 Index = 1; ; Index++)
	{
		const FString CandidateId = FString::Printf(TEXT("%s-%s-%02d"), *LoadedBuildingId, *LevelCode(ActiveFloor), Index);
		if (!UsedRoomIds.Contains(CandidateId))
		{
			return CandidateId;
		}
	}
}

AInteriorRoom* AInteriorGenerator::CreateRoomFromFootprint(const TArray<FVector2D>& Footprint,const FString& RoomId,const FString& RoomName,bool bIsPublic,bool bRequiresKey,bool bAllowOverlap, FString& OutError)
{
	return CreateRoomFromFootprintWithTags(Footprint, RoomId, RoomName, bIsPublic, bRequiresKey, bAllowOverlap, OutError, {});
}

static void RebindCopiedOpenings(TArray<FInteriorOpening>& Openings, const FString& Owner)
{
	for (auto& Opening : Openings)
	{
		Opening.InputId = Owner;
		// The new opening keeps its shape. The previous room's destination is location-specific.
		if (Opening.Type == EInteriorOpeningType::Door) Opening.ConnectsTo = TEXT("corridor");
	}
}

AInteriorRoom* AInteriorGenerator::CreateRoomFromFootprintWithTags(const TArray<FVector2D>& Footprint, const FString& RoomId,
	const FString& RoomName, bool bIsPublic, bool bRequiresKey, bool bAllowOverlap, FString& OutError, const TArray<FString>& InTags,
	const FString& InRoomType, TArray<FInteriorOpening> CopiedOpenings, ERoomTransitPolicy TransitPolicy)
{
	OutError.Empty();

	if (LoadedBuildingId.IsEmpty() || !Generator)
	{
		UE_LOG(LogTemp, Error, TEXT("CreateRoomFromFootprint: no building interior currently loaded"));
		OutError = TEXT("No building interior is currently loaded.");
		return nullptr;
	}

	const FInteriorFloorInfo* FloorInfo = FloorInfoByLevel.Find(ActiveFloor);
	if (!FloorInfo)
	{
		UE_LOG(LogTemp, Error, TEXT("CreateRoomFromFootprint: active floor %d doesn't exist"), ActiveFloor);
		OutError = TEXT("The active floor doesn't exist.");
		return nullptr;
	}

	APolyBuilding* Building = Generator->FindBuildingById(LoadedBuildingId);
	if (!Building)
	{
		UE_LOG(LogTemp, Error, TEXT("CreateRoomFromFootprint: building '%s' no longer exists"), *LoadedBuildingId);
		OutError = TEXT("The building no longer exists.");
		return nullptr;
	}

	if (Footprint.Num() < 3)
	{
		UE_LOG(LogTemp, Error, TEXT("CreateRoomFromFootprint: needs at least 3 footprint points (has %d)"), Footprint.Num());
		OutError = TEXT("A room needs at least 3 points.");
		return nullptr;
	}

	if (InteriorGen_PolygonSelfIntersects(Footprint))
	{
		UE_LOG(LogTemp, Error, TEXT("CreateRoomFromFootprint: footprint crosses itself - fix the outline before finishing"));
		OutError = TEXT("The outline crosses itself - fix it before finishing.");
		return nullptr;
	}

	// Whole-footprint check, not just a center point (a prefab shape placed near the building's own
	// wall can have its center inside while a corner still pokes outside it).
	if (!IsFootprintFullyInsidePolygon(Footprint, Building->GetFootprint()))
	{
		UE_LOG(LogTemp, Error, TEXT("CreateRoomFromFootprint: footprint extends outside the building's outline"));
		OutError = TEXT("It extends outside the building's outline.");
		return nullptr;
	}

	// Unlike a drag (see CommitRoomMove), there's no "already had a valid spot to revert to" for a
	// brand new room, so overlap is rejected outright here rather than allowed-then-corrected.
	if (const FInteriorRoomList* ExistingRooms = RoomsByFloor.Find(ActiveFloor))
	{
		for (const AInteriorRoom* Other : ExistingRooms->Rooms)
		{
			if (Other && DoFootprintsOverlap(Footprint, true, Other->GetFootprint(), Other->IsClosedLoop(), OverlapToleranceWorldUnits / Generator->GetScale()))
			{
				UE_LOG(LogTemp, Error, TEXT("CreateRoomFromFootprint: footprint overlaps existing room/wall '%s'"), *Other->RoomId);
				OutError = FString::Printf(TEXT("It overlaps an existing room/wall ('%s')."), *Other->RoomId);
				return nullptr;
			}
		}
	}

	if (DoesFootprintBlockConnector(Footprint, /*bClosedLoop=*/true, ActiveFloor))
	{
		UE_LOG(LogTemp, Error, TEXT("CreateRoomFromFootprint: footprint would wall in an elevator/stairs/escalator"));
		OutError = TEXT("It would wall in an elevator/stairs/escalator.");
		return nullptr;
	}

	const FString ResolvedId = RoomId.IsEmpty() ? PeekNextRoomId() : RoomId;
	if (UsedRoomIds.Contains(ResolvedId))
	{
		UE_LOG(LogTemp, Error, TEXT("CreateRoomFromFootprint: room id '%s' is already in use"), *ResolvedId);
		OutError = FString::Printf(TEXT("The room id '%s' is already in use."), *ResolvedId);
		return nullptr;
	}

	if (!GetWorld())
	{
		OutError = TEXT("No world to spawn the room into.");
		return nullptr;
	}

	const float Scale = Generator->GetScale();
	const float FloorBaseZ = Building->GetLevelBaseZ(ActiveFloor);

	AInteriorRoom* Room = GetWorld()->SpawnActor<AInteriorRoom>(FVector::ZeroVector, FRotator::ZeroRotator);
	if (Room)
	{
		Room->SetTypeColourShown(bRoomColoursVisible);
		Room->RoomId = ResolvedId;
		Room->NavigationId = FGuid::NewGuid().ToString(EGuidFormats::Digits);
		Room->RoomName = MakeUniqueRoomName(RoomName.IsEmpty() ? ResolvedId : RoomName);
		Room->RoomTags = NavigationSearch::NormalizeTags(InTags);
		Room->RoomType = RoomTypes::Normalize(InRoomType);
		Room->TransitPolicy = TransitPolicy;
		Room->FloorLevel = ActiveFloor;
		Room->bIsPublic = bIsPublic;
		Room->bRequiresKey = bRequiresKey;
		RebindCopiedOpenings(CopiedOpenings, ResolvedId);
		Room->BuildWalls(Footprint, Scale, Building->BuildingOffset, FloorBaseZ, FloorInfo->WallHeight, FloorInfo->WallThickness, CopiedOpenings, /*bClosedLoop=*/true);

		RoomsByFloor.FindOrAdd(ActiveFloor).Rooms.Add(Room);
		UsedRoomIds.Add(ResolvedId);
		RecordHistorySnapshot();
	}
	return Room;
}

// An open wall may bend, but may not cross, touch a non-adjacent segment, or double back along itself.
static bool InteriorGen_WallSelfIntersects(const TArray<FVector2D>& Points)
{
	constexpr double Tolerance = 1e-5;
	for (int32 i = 0; i < Points.Num(); ++i)
	{
		if (!FMath::IsFinite(Points[i].X) || !FMath::IsFinite(Points[i].Y)) return true;
		if (i + 1 >= Points.Num()) break;
		const FVector2D A = Points[i], B = Points[i + 1];
		if (FVector2D::Distance(A, B) <= Tolerance) return true;
		for (int32 j = i + 1; j + 1 < Points.Num(); ++j)
		{
			const FVector2D C = Points[j], D = Points[j + 1];
			if (i == 0 && j + 1 == Points.Num() - 1 && D.Equals(A, Tolerance))
			{
				// Closing a loop shares its first joint. It must not retrace either adjoining segment.
				if (FVector2D::DotProduct(A - C, B - A) < 0 &&
					(InteriorGen_DistancePointToSegment2D(B, C, A) <= Tolerance ||
					 InteriorGen_DistancePointToSegment2D(C, A, B) <= Tolerance)) return true;
				continue;
			}
			if (j == i + 1)
			{
				// Adjacent segments share B; only an overlap beyond that joint is invalid.
				if (FVector2D::DotProduct(B - A, D - C) < 0 &&
					(InteriorGen_DistancePointToSegment2D(D, A, B) <= Tolerance ||
					 InteriorGen_DistancePointToSegment2D(A, C, D) <= Tolerance)) return true;
				continue;
			}
			if (InteriorGen_SegmentsIntersect(A, B, C, D) ||
				InteriorGen_DistancePointToSegment2D(A, C, D) <= Tolerance ||
				InteriorGen_DistancePointToSegment2D(B, C, D) <= Tolerance ||
				InteriorGen_DistancePointToSegment2D(C, A, B) <= Tolerance ||
				InteriorGen_DistancePointToSegment2D(D, A, B) <= Tolerance) return true;
		}
	}
	return false;
}

bool AInteriorGenerator::ValidateWallPath(const TArray<FVector2D>& Points, FString& OutError, bool bDrawingRoom) const
{
	OutError.Empty();
	const APolyBuilding* Building = Generator ? Generator->FindBuildingById(LoadedBuildingId) : nullptr;
	if (!Building || !FloorInfoByLevel.Contains(ActiveFloor)) { OutError = TEXT("No active building floor is available."); return false; }
	if (Points.IsEmpty()) return true;
	if (InteriorGen_WallSelfIntersects(Points))
	{
		OutError = bDrawingRoom ? TEXT("The room outline crosses or overlaps itself, or contains an invalid or repeated point.") : TEXT("The wall crosses or overlaps itself, or contains an invalid or repeated point.");
		return false;
	}
	if (!IsFootprintFullyInsidePolygon(Points, Building->GetFootprint(), false))
	{
		OutError = bDrawingRoom ? TEXT("The room outline extends outside the building's outline.") : TEXT("The wall extends outside the building's outline.");
		return false;
	}

	// Same overlap/connector-block checks CreateRoomFromFootprint runs for a closed room, adapted for
	// an open polyline (bClosedLoop=false throughout - DoFootprintsOverlap/DoesFootprintBlockConnector
	// both already support open loops, this was simply never wired up here before) - a wall previously
	// had no geometric validation at all, so it could be drawn straight through an existing room,
	// another wall, or an elevator/stairs/escalator shaft.
	if (const FInteriorRoomList* ExistingRooms = RoomsByFloor.Find(ActiveFloor))
	{
		for (const AInteriorRoom* Other : ExistingRooms->Rooms)
		{
			if (!Other) continue;
			const auto& Outline = Other->GetFootprint();
			// A wall may start or run inside a room: it is a partition there (PAT-195).
			if (DoFootprintsOverlap(Points, false, Outline, Other->IsClosedLoop(), OverlapToleranceWorldUnits / Generator->GetScale()))
			{
				OutError = FString::Printf(TEXT("It overlaps an existing room/wall ('%s')."), *Other->RoomId);
				return false;
			}
		}
	}

	if (DoesFootprintBlockConnector(Points, /*bClosedLoop=*/false, ActiveFloor))
	{
		OutError = TEXT("It would cut through an elevator/stairs/escalator.");
		return false;
	}

	return true;
}

AInteriorRoom* AInteriorGenerator::CreateWallFromPoints(const TArray<FVector2D>& Points, const FString& WallId, FString& OutError)
{
	return CreateWallFromPoints(Points, WallId, OutError, {}, FString());
}

AInteriorRoom* AInteriorGenerator::CreateWallFromPoints(const TArray<FVector2D>& Points, const FString& WallId, FString& OutError,
	TArray<FInteriorOpening> CopiedOpenings, const FString& WallName)
{
	OutError.Empty();

	if (LoadedBuildingId.IsEmpty() || !Generator)
	{
		UE_LOG(LogTemp, Error, TEXT("CreateWallFromPoints: no building interior currently loaded"));
		OutError = TEXT("No building interior is currently loaded.");
		return nullptr;
	}

	const FInteriorFloorInfo* FloorInfo = FloorInfoByLevel.Find(ActiveFloor);
	if (!FloorInfo)
	{
		UE_LOG(LogTemp, Error, TEXT("CreateWallFromPoints: active floor %d doesn't exist"), ActiveFloor);
		OutError = TEXT("The active floor doesn't exist.");
		return nullptr;
	}

	APolyBuilding* Building = Generator->FindBuildingById(LoadedBuildingId);
	if (!Building)
	{
		UE_LOG(LogTemp, Error, TEXT("CreateWallFromPoints: building '%s' no longer exists"), *LoadedBuildingId);
		OutError = TEXT("The building no longer exists.");
		return nullptr;
	}

	if (Points.Num() < 2)
	{
		UE_LOG(LogTemp, Error, TEXT("CreateWallFromPoints: needs at least 2 points (has %d)"), Points.Num());
		OutError = TEXT("A wall needs at least 2 points.");
		return nullptr;
	}
	if (!ValidateWallPath(Points, OutError))
	{
		if (OutError.Contains(TEXT("overlaps an existing"))) UE_LOG(LogTemp, Error, TEXT("CreateWallFromPoints: wall overlaps existing room/wall"));
		return nullptr;
	}

	// Shares the room id namespace/uniqueness check and auto-numbering - a wall is just an
	// open-loop room as far as ids/floors are concerned.
	const FString ResolvedId = WallId.IsEmpty() ? PeekNextRoomId() : WallId;
	if (UsedRoomIds.Contains(ResolvedId))
	{
		UE_LOG(LogTemp, Error, TEXT("CreateWallFromPoints: id '%s' is already in use"), *ResolvedId);
		OutError = FString::Printf(TEXT("The wall id '%s' is already in use."), *ResolvedId);
		return nullptr;
	}

	if (!GetWorld())
	{
		OutError = TEXT("No world to spawn the wall into.");
		return nullptr;
	}

	const float Scale = Generator->GetScale();
	const float FloorBaseZ = Building->GetLevelBaseZ(ActiveFloor);

	AInteriorRoom* Wall = GetWorld()->SpawnActor<AInteriorRoom>(FVector::ZeroVector, FRotator::ZeroRotator);
	if (Wall)
	{
		Wall->RoomId = ResolvedId;
		Wall->RoomName = MakeUniqueRoomName(WallName.IsEmpty() ? ResolvedId : WallName);
		Wall->FloorLevel = ActiveFloor;
		Wall->bIsPublic = true;
		Wall->bRequiresKey = false;
		RebindCopiedOpenings(CopiedOpenings, ResolvedId);
		Wall->BuildWalls(Points, Scale, Building->BuildingOffset, FloorBaseZ, FloorInfo->WallHeight, FloorInfo->WallThickness, CopiedOpenings, /*bClosedLoop=*/false);

		RoomsByFloor.FindOrAdd(ActiveFloor).Rooms.Add(Wall);
		UsedRoomIds.Add(ResolvedId);
		RecordHistorySnapshot();
	}

	return Wall;
}

bool AInteriorGenerator::DoesFootprintBlockConnector(const TArray<FVector2D>& Footprint, bool bClosedLoop, int32 Level) const
{
	const FInteriorFloorInfo* FloorInfo = FloorInfoByLevel.Find(Level);
	if (!FloorInfo || Footprint.Num() < 2)
	{
		return false;
	}

	const float Scale = Generator ? Generator->GetScale() : 1.f;
	// FloorInfo->WallThickness is world-space cm, but EdgeA/EdgeB/NodeCorners below are all footprint-
	// space (pre-scale) points - dividing by Scale converts the threshold down to match, instead of
	// comparing a world-space distance directly against a footprint-space one (a straight unit
	// mismatch, not just a "Scale~10 assumption" - see project memory). At Scale=10 this happened to
	// read as a plausible ~1m real tolerance by coincidence; at Scale=100 the undivided version
	// ballooned to ~10m.
	const float HalfWallThickness = (FloorInfo->WallThickness * 0.5f) / Scale;
	const int32 NumPoints = Footprint.Num();
	const int32 NumEdges = bClosedLoop ? NumPoints : NumPoints - 1;

	for (const FInteriorNavNode& Node : NavNodes)
	{
		if (Node.Level != Level)
		{
			continue;
		}

		// The connector's own real (rotated/scaled) footprint rectangle (see CanPlaceConnectorOnFloor's
		// own comment on this same conversion) - checking against just Node.Position would miss a wall
		// passing through the connector's footprint without touching its exact center point.
		TArray<FVector2D> LocalCorners;
		GetConnectorFootprintCorners(Node.Type, Node.RotationDegrees, Node.SizeScale, LocalCorners);
		if (LocalCorners.Num() == 0)
		{
			continue;
		}
		FVector2D NodeCorners[4];
		for (int32 c = 0; c < 4; c++)
		{
			NodeCorners[c] = Node.Position + LocalCorners[c] / FMath::Max(Scale, KINDA_SMALL_NUMBER);
		}

		for (int32 i = 0; i < NumEdges; i++)
		{
			const FVector2D& EdgeA = Footprint[i];
			const FVector2D& EdgeB = Footprint[(i + 1) % NumPoints];
			for (int32 c = 0; c < 4; c++)
			{
				if (InteriorGen_DistanceSegmentToSegment2D(EdgeA, EdgeB, NodeCorners[c], NodeCorners[(c + 1) % 4]) < HalfWallThickness)
				{
					return true;
				}
			}
		}
	}

	return false;
}

FString AInteriorGenerator::ConsumeConnectorFailure() const
{
	FString Reason = LastConnectorFailure;
	LastConnectorFailure.Reset();
	return Reason;
}

const AInteriorRoom* AInteriorGenerator::FindEnclosingRoomWithoutDoor(FVector2D Position, int32 Level) const
{
	const FInteriorRoomList* RoomList = RoomsByFloor.Find(Level);
	if (!RoomList) return nullptr;
	for (const AInteriorRoom* Room : RoomList->Rooms)
	{
		if (!Room || !Room->IsClosedLoop() || !InteriorGen_IsPointInPolygon(Position, Room->GetFootprint())) continue;
		const bool bHasDoor = Room->GetOpenings().ContainsByPredicate([](const FInteriorOpening& Opening) { return Opening.Type == EInteriorOpeningType::Door; });
		if (!bHasDoor) return Room;
	}
	return nullptr;
}

bool AInteriorGenerator::CanPlaceConnectorOnFloor(EInteriorNavNodeType Type, FVector2D Position, int32 Level, float RotationDegrees, float SizeScale, const FString& IgnoreGroupId, bool bLogFailures) const
{
	LastConnectorFailure.Reset();
	// The reason always names the floor, because the one in the way is often not the floor being looked at.
	auto Fail = [this, Level](const FString& Why)
	{
		LastConnectorFailure = FString::Printf(TEXT("Floor %s: %s"), *LayoutValidation::LevelLabel(Level), *Why);
		return false;
	};

	const FInteriorFloorInfo* FloorInfo = FloorInfoByLevel.Find(Level);
	if (!FloorInfo)
	{
		if (bLogFailures) UE_LOG(LogTemp, Error, TEXT("Connector placement: floor %d doesn't exist"), Level);
		return Fail(TEXT("the building has no such floor."));
	}

	APolyBuilding* Building = Generator ? Generator->FindBuildingById(LoadedBuildingId) : nullptr;
	if (!Building)
	{
		if (bLogFailures) UE_LOG(LogTemp, Error, TEXT("Connector placement: building '%s' no longer exists"), *LoadedBuildingId);
		return Fail(TEXT("the building is not loaded."));
	}

	const float Scale = Generator->GetScale();

	// The connector's real (rotated/scaled) 3D footprint rectangle, centered on Position -
	// GetConnectorFootprintCorners is defined in world units (matching AInteriorConnectorMarker's own
	// mesh), converted down to this function's own pre-scale space (matching Building->GetFootprint()/
	// Room->GetFootprint()'s own convention) rather than converting everything else up to world space.
	TArray<FVector2D> LocalCorners;
	GetConnectorFootprintCorners(Type, RotationDegrees, SizeScale, LocalCorners);
	if (LocalCorners.Num() == 0)
	{
		// PathNode - no footprint to validate.
		return true;
	}
	TArray<FVector2D> Corners;
	Corners.Reserve(4);
	for (const FVector2D& Local : LocalCorners)
	{
		Corners.Add(Position + Local / FMath::Max(Scale, KINDA_SMALL_NUMBER));
	}

	if (!IsFootprintFullyInsidePolygon(Corners, Building->GetFootprint()))
	{
		if (bLogFailures) UE_LOG(LogTemp, Error, TEXT("Connector placement: its footprint doesn't fit inside the building's outline on floor %d"), Level);
		return Fail(TEXT("it would stick out of the building's outer wall."));
	}

	// Being inside a room's open interior is fine (that's an explicitly supported placement, unlike
	// a room or door) - only the connector's footprint overlapping a wall's own solid thickness is
	// rejected. Checks the whole rectangle now, not just Position, since AInteriorConnectorMarker's
	// real 3D geometry can be considerably bigger than the single point this used to validate.
	if (const FInteriorRoomList* RoomList = RoomsByFloor.Find(Level))
	{
		// See DoesFootprintBlockConnector's own comment on why this divides by Scale - WallThickness
		// is world-space cm, but Corners/EdgeA/EdgeB below are all footprint-space.
		const float HalfWallThickness = (FloorInfo->WallThickness * 0.5f) / Scale;
		for (const AInteriorRoom* Room : RoomList->Rooms)
		{
			if (!Room)
			{
				continue;
			}

			const TArray<FVector2D>& RoomFootprint = Room->GetFootprint();
			const int32 NumPoints = RoomFootprint.Num();
			const int32 NumEdges = Room->IsClosedLoop() ? NumPoints : NumPoints - 1;
			for (int32 i = 0; i < NumEdges; i++)
			{
				const FVector2D& EdgeA = RoomFootprint[i];
				const FVector2D& EdgeB = RoomFootprint[(i + 1) % NumPoints];
				for (int32 c = 0; c < 4; c++)
				{
					if (InteriorGen_DistanceSegmentToSegment2D(Corners[c], Corners[(c + 1) % 4], EdgeA, EdgeB) < HalfWallThickness)
					{
						if (bLogFailures) UE_LOG(LogTemp, Error, TEXT("Connector placement: its footprint overlaps a wall on floor %d"), Level);
						return Fail(FString::Printf(TEXT("it overlaps the wall of %s '%s'."), Room->IsClosedLoop() ? TEXT("room") : TEXT("wall"),
							Room->RoomName.IsEmpty() ? *Room->RoomId : *Room->RoomName));
					}
				}
			}
		}
	}

	// Also can't overlap another connector's own footprint on this floor (elevators/stairs/escalators
	// placed on top of each other) - IgnoreGroupId skips nodes belonging to the connector being
	// rotated/scaled itself (see this function's own header comment), which already legitimately sit
	// exactly here.
	for (const FInteriorNavNode& Node : NavNodes)
	{
		if (Node.Level != Level || (!IgnoreGroupId.IsEmpty() && Node.ConnectorGroupId == IgnoreGroupId))
		{
			continue;
		}

		TArray<FVector2D> OtherLocalCorners;
		GetConnectorFootprintCorners(Node.Type, Node.RotationDegrees, Node.SizeScale, OtherLocalCorners);
		if (OtherLocalCorners.Num() == 0)
		{
			continue;
		}
		TArray<FVector2D> OtherCorners;
		OtherCorners.Reserve(4);
		for (const FVector2D& Local : OtherLocalCorners)
		{
			OtherCorners.Add(Node.Position + Local / FMath::Max(Scale, KINDA_SMALL_NUMBER));
		}

		if (DoFootprintsOverlap(Corners, true, OtherCorners, true, OverlapToleranceWorldUnits / Scale))
		{
			if (bLogFailures) UE_LOG(LogTemp, Error, TEXT("Connector placement: its footprint overlaps another connector ('%s') on floor %d"), *Node.ConnectorGroupId, Level);
			return Fail(FString::Printf(TEXT("it overlaps another %s."),
				Node.Type == EInteriorNavNodeType::Elevator ? TEXT("elevator") : Node.Type == EInteriorNavNodeType::Stairs ? TEXT("staircase") : TEXT("escalator")));
		}
	}

	// Also can't overlap a neighboring building's own footprint - buildings live at their own
	// BuildingOffset in world space, so this check (unlike the two above) works in world units.
	TArray<FVector2D> WorldCorners;
	WorldCorners.Reserve(4);
	for (const FVector2D& Corner : Corners)
	{
		WorldCorners.Add((Corner + Building->BuildingOffset) * Scale);
	}
	for (APolyBuilding* OtherBuilding : Generator->GetAllBuildings())
	{
		if (!OtherBuilding || OtherBuilding == Building)
		{
			continue;
		}

		TArray<FVector2D> OtherWorldFootprint;
		OtherWorldFootprint.Reserve(OtherBuilding->GetFootprint().Num());
		for (const FVector2D& Point : OtherBuilding->GetFootprint())
		{
			OtherWorldFootprint.Add((Point + OtherBuilding->BuildingOffset) * Scale);
		}

		// Already world-space (both footprints were converted just above) - the bare world tolerance,
		// not divided by Scale again.
		if (DoFootprintsOverlap(WorldCorners, true, OtherWorldFootprint, true, OverlapToleranceWorldUnits))
		{
			if (bLogFailures) UE_LOG(LogTemp, Error, TEXT("Connector placement: its footprint overlaps building '%s'"), *OtherBuilding->BuildingId);
			return Fail(FString::Printf(TEXT("it overlaps the building '%s'."), OtherBuilding->BuildingName.IsEmpty() ? *OtherBuilding->BuildingId : *OtherBuilding->BuildingName));
		}
	}

	return true;
}

void AInteriorGenerator::SpawnConnectorMarker(FInteriorNavNode& Node, APolyBuilding* Building)
{
	if (Node.Type == EInteriorNavNodeType::PathNode || !Building || !Generator)
	{
		return;
	}

	AInteriorConnectorMarker* Marker = GetWorld()->SpawnActor<AInteriorConnectorMarker>(FVector::ZeroVector, FRotator::ZeroRotator);
	if (!Marker)
	{
		return;
	}

	Node.MarkerActor = Marker;
	RebuildConnectorMarker(Node, Building);
}

void AInteriorGenerator::RebuildConnectorMarker(FInteriorNavNode& Node, APolyBuilding* Building) const
{
	if (!Node.MarkerActor || !Building || !Generator)
	{
		return;
	}

	const float Scale = Generator->GetScale();
	const FVector2D WorldCenter = (Node.Position + Building->BuildingOffset) * Scale;
	const float FloorBaseZ = Building->GetLevelBaseZ(Node.Level);
	Node.MarkerActor->BuildMarker(Node.Type, WorldCenter, FloorBaseZ, Building->GetFloorHeight(), Node.RotationDegrees, Node.SizeScale);
	Node.MarkerActor->SetOwnerGroupId(Node.ConnectorGroupId);
	Node.MarkerActor->SetActorHiddenInGame(Node.Level != ActiveFloor);
	Node.MarkerActor->SetActorEnableCollision(Node.Level == ActiveFloor);
}

FString AInteriorGenerator::PlaceConnectorNode(EInteriorNavNodeType Type, FVector2D Position, const TArray<int32>& ConnectsToFloors)
{
	if (LoadedBuildingId.IsEmpty() || !Generator)
	{
		UE_LOG(LogTemp, Error, TEXT("PlaceConnectorNode: no building interior currently loaded"));
		return FString();
	}

	APolyBuilding* Building = Generator->FindBuildingById(LoadedBuildingId);
	if (!Building)
	{
		UE_LOG(LogTemp, Error, TEXT("PlaceConnectorNode: building '%s' no longer exists"), *LoadedBuildingId);
		return FString();
	}

	// A connector shaft has to be clear space all the way through the building - one blocked floor
	// makes the whole thing unplaceable rather than silently connecting fewer floors than asked for
	// (which would be easy to miss and would leave navigation with a connector that mysteriously
	// doesn't reach a floor it looks like it should). So this validates every requested floor
	// first, and only creates anything once all of them pass.
	for (int32 Level : ConnectsToFloors)
	{
		// A freshly placed connector always starts unrotated/unscaled (0 degrees, 1x) - RotateConnectorGroup/
		// ScaleConnectorGroup adjust it afterward, once it's selected.
		if (!CanPlaceConnectorOnFloor(Type, Position, Level, 0.f, 1.f))
		{
			UE_LOG(LogTemp, Error, TEXT("PlaceConnectorNode: nothing placed"));
			return FString();
		}
	}

	// Each group represents one physical shaft. Duplicate floor inputs must not create duplicate nodes.
	TArray<int32> Floors;
	for (int32 Level : ConnectsToFloors) Floors.AddUnique(Level);
	if (Floors.IsEmpty()) return FString();

	TSet<FString> ExistingIds;
	for (const FInteriorNavNode& Node : NavNodes)
	{
		ExistingIds.Add(Node.ConnectorGroupId);
		ExistingIds.Add(Node.Id);
	}
	FString GroupId;
	for (int32 Index = 1; ; ++Index)
	{
		GroupId = FString::Printf(TEXT("%s-NAV-%02d"), *LoadedBuildingId, Index);
		if (!ExistingIds.Contains(GroupId) && !Floors.ContainsByPredicate([&](int32 Level)
		{
			return ExistingIds.Contains(FString::Printf(TEXT("%s-F%s"), *GroupId, *LevelCode(Level)));
		}))
		{
			break;
		}
	}
	for (int32 Level : Floors)
	{
		FInteriorNavNode Node;
		Node.Id = FString::Printf(TEXT("%s-F%s"), *GroupId, *LevelCode(Level));
		Node.Type = Type;
		Node.Level = Level;
		Node.Position = Position;
		Node.ConnectsFloors = Floors;
		Node.ConnectorGroupId = GroupId;
		NavNodes.Add(Node);
		SpawnConnectorMarker(NavNodes.Last(), Building);
	}

	UE_LOG(LogTemp, Warning, TEXT("Placed connector '%s' on %d floor(s)"), *GroupId, Floors.Num());

	RecordHistorySnapshot();
	return GroupId;
}

bool AInteriorGenerator::DeleteConnectorGroup(const FString& GroupId)
{
	for (FInteriorNavNode& Node : NavNodes)
	{
		if (Node.ConnectorGroupId == GroupId && Node.MarkerActor)
		{
			Node.MarkerActor->Destroy();
		}
	}

	const int32 RemovedCount = NavNodes.RemoveAll([&GroupId](const FInteriorNavNode& Node)
	{
		return Node.ConnectorGroupId == GroupId;
	});

	if (RemovedCount > 0)
	{
		UE_LOG(LogTemp, Warning,
			TEXT("Deleted connector '%s' (%d node(s))"),
			*GroupId, RemovedCount);

		RecordHistorySnapshot();
		return true;
	}

	UE_LOG(LogTemp, Error, TEXT("DeleteConnectorGroup: '%s' not found"), *GroupId);
	return false;
}

bool AInteriorGenerator::SetConnectorFloors(const FString& GroupId, const TArray<int32>& NewConnectsToFloors)
{
	if (NewConnectsToFloors.Num() == 0)
	{
		UE_LOG(LogTemp, Error, TEXT("SetConnectorFloors: '%s' needs at least one floor - use DeleteConnectorGroup to remove it entirely"), *GroupId);
		return false;
	}

	EInteriorNavNodeType Type = EInteriorNavNodeType::PathNode;
	FVector2D Position = FVector2D::ZeroVector;
	float RotationDegrees = 0.f;
	float SizeScale = 1.f;
	TArray<int32> CurrentFloors;
	bool bTemplateIsActiveFloor = false;
	for (const FInteriorNavNode& Node : NavNodes)
	{
		if (Node.ConnectorGroupId == GroupId)
		{
			// A new floor is made like the floor being edited, when the connector is on it (the floors are not alike any more), else like the last one.
			if (!bTemplateIsActiveFloor)
			{
				Type = Node.Type;
				Position = Node.Position;
				RotationDegrees = Node.RotationDegrees;
				SizeScale = Node.SizeScale;
				bTemplateIsActiveFloor = Node.Level == ActiveFloor;
			}
			CurrentFloors.Add(Node.Level);
		}
	}

	if (CurrentFloors.Num() == 0)
	{
		UE_LOG(LogTemp, Error, TEXT("SetConnectorFloors: '%s' not found"), *GroupId);
		return false;
	}

	// Same all-or-nothing reasoning as PlaceConnectorNode - only the newly-added floors need
	// (re-)validating, a floor already in CurrentFloors already has a node sitting there. Uses the
	// connector's EXISTING rotation/scale (extracted above) - adding a floor to an already-rotated/
	// scaled connector shouldn't reset it back to defaults.
	for (int32 Level : NewConnectsToFloors)
	{
		if (!CurrentFloors.Contains(Level) && !CanPlaceConnectorOnFloor(Type, Position, Level, RotationDegrees, SizeScale, GroupId))
		{
			UE_LOG(LogTemp, Error, TEXT("SetConnectorFloors: '%s' unchanged"), *GroupId);
			return false;
		}
	}

	// Drop nodes for floors no longer in the list (destroying their 3D markers first).
	for (FInteriorNavNode& Node : NavNodes)
	{
		if (Node.ConnectorGroupId == GroupId && !NewConnectsToFloors.Contains(Node.Level) && Node.MarkerActor)
		{
			Node.MarkerActor->Destroy();
		}
	}
	NavNodes.RemoveAll([&GroupId, &NewConnectsToFloors](const FInteriorNavNode& Node)
	{
		return Node.ConnectorGroupId == GroupId && !NewConnectsToFloors.Contains(Node.Level);
	});

	// Every remaining node reflects the same full floor list.
	for (FInteriorNavNode& Node : NavNodes)
	{
		if (Node.ConnectorGroupId == GroupId)
		{
			Node.ConnectsFloors = NewConnectsToFloors;
		}
	}

	// Add nodes for newly-added floors.
	APolyBuilding* Building = Generator ? Generator->FindBuildingById(LoadedBuildingId) : nullptr;
	for (int32 Level : NewConnectsToFloors)
	{
		if (CurrentFloors.Contains(Level))
		{
			continue;
		}

		FInteriorNavNode NewNode;
		NewNode.Id = FString::Printf(TEXT("%s-F%s"), *GroupId, *LevelCode(Level));
		NewNode.Type = Type;
		NewNode.Level = Level;
		NewNode.Position = Position;
		NewNode.ConnectsFloors = NewConnectsToFloors;
		NewNode.ConnectorGroupId = GroupId;
		NewNode.RotationDegrees = RotationDegrees;
		NewNode.SizeScale = SizeScale;
		NavNodes.Add(NewNode);
		SpawnConnectorMarker(NavNodes.Last(), Building);
	}
	UE_LOG(LogTemp, Warning,
		TEXT("Updated connector '%s' floors"),
		*GroupId);

	RecordHistorySnapshot();
	return true;
}

TMap<int32, FVector2D> AInteriorGenerator::GetConnectorPositions(const FString& GroupId, int32 OnlyLevel) const
{
	TMap<int32, FVector2D> Positions;
	for (const FInteriorNavNode& Node : NavNodes)
	{
		if (Node.ConnectorGroupId == GroupId && (OnlyLevel == 0 || Node.Level == OnlyLevel))
		{
			Positions.Add(Node.Level, Node.Position);
		}
	}
	return Positions;
}

bool AInteriorGenerator::SetConnectorPositions(const FString& GroupId, const TMap<int32, FVector2D>& NewPositions)
{
	TArray<FInteriorNavNode*> Moving;
	for (FInteriorNavNode& Node : NavNodes)
	{
		if (Node.ConnectorGroupId == GroupId && NewPositions.Contains(Node.Level))
		{
			Moving.Add(&Node);
		}
	}
	if (Moving.IsEmpty())
	{
		return false;
	}

	bool bAnyMoved = false;
	for (const FInteriorNavNode* Node : Moving)
	{
		const FVector2D& NewPosition = NewPositions.FindChecked(Node->Level);
		bAnyMoved |= !NewPosition.Equals(Node->Position, 0.0001);
		if (!CanPlaceConnectorOnFloor(Node->Type, NewPosition, Node->Level, Node->RotationDegrees, Node->SizeScale, GroupId, false))
		{
			return false;
		}
	}
	if (!bAnyMoved)
	{
		return true;
	}

	APolyBuilding* Building = Generator ? Generator->FindBuildingById(LoadedBuildingId) : nullptr;
	for (FInteriorNavNode* Node : Moving)
	{
		Node->Position = NewPositions.FindChecked(Node->Level);
		RebuildConnectorMarker(*Node, Building);
	}
	NotifyNavigationLayoutChanged();
	return true;
}

bool AInteriorGenerator::RotateConnectorGroup(const FString& GroupId, float DeltaDegrees, int32 OnlyLevel)
{
	TArray<FInteriorNavNode*> GroupNodes;
	for (FInteriorNavNode& Node : NavNodes)
	{
		if (Node.ConnectorGroupId == GroupId && (OnlyLevel == 0 || Node.Level == OnlyLevel))
		{
			GroupNodes.Add(&Node);
		}
	}
	if (GroupNodes.Num() == 0)
	{
		return false;
	}

	// Each floor node turns from its own orientation. All-or-nothing across the nodes being turned, same reasoning as PlaceConnectorNode - this is
	// called every tick while a rotate key/button is held, so a silent no-op (no log spam) once any floor would be blocked.
	for (const FInteriorNavNode* Node : GroupNodes)
	{
		if (!CanPlaceConnectorOnFloor(Node->Type, Node->Position, Node->Level, Node->RotationDegrees + DeltaDegrees, Node->SizeScale, GroupId))
		{
			return false;
		}
	}

	APolyBuilding* Building = Generator ? Generator->FindBuildingById(LoadedBuildingId) : nullptr;
	for (FInteriorNavNode* Node : GroupNodes)
	{
		Node->RotationDegrees += DeltaDegrees;
		RebuildConnectorMarker(*Node, Building);
	}
	NotifyNavigationLayoutChanged();
	return true;
}

bool AInteriorGenerator::ScaleConnectorGroup(const FString& GroupId, float DeltaScale, int32 OnlyLevel)
{
	TArray<FInteriorNavNode*> GroupNodes;
	for (FInteriorNavNode& Node : NavNodes)
	{
		if (Node.ConnectorGroupId == GroupId && (OnlyLevel == 0 || Node.Level == OnlyLevel))
		{
			GroupNodes.Add(&Node);
		}
	}
	if (GroupNodes.Num() == 0)
	{
		return false;
	}

	// Each floor node grows or shrinks from its own size (clamped); the ones already at the limit stay.
	bool bAnyChanges = false;
	for (const FInteriorNavNode* Node : GroupNodes)
	{
		bAnyChanges |= !FMath::IsNearlyEqual(FMath::Clamp(Node->SizeScale + DeltaScale, MinConnectorScale, MaxConnectorScale), Node->SizeScale);
	}
	if (!bAnyChanges)
	{
		// Already at the min/max clamp - nothing to do (and nothing to log; Grow/Shrink buttons are
		// clicked repeatedly right up against the limit in normal use).
		return false;
	}

	for (const FInteriorNavNode* Node : GroupNodes)
	{
		const float NewScale = FMath::Clamp(Node->SizeScale + DeltaScale, MinConnectorScale, MaxConnectorScale);
		if (!CanPlaceConnectorOnFloor(Node->Type, Node->Position, Node->Level, Node->RotationDegrees, NewScale, GroupId))
		{
			UE_LOG(LogTemp, Error, TEXT("ScaleConnectorGroup: '%s' unchanged"), *GroupId);
			return false;
		}
	}

	APolyBuilding* Building = Generator ? Generator->FindBuildingById(LoadedBuildingId) : nullptr;
	for (FInteriorNavNode* Node : GroupNodes)
	{
		Node->SizeScale = FMath::Clamp(Node->SizeScale + DeltaScale, MinConnectorScale, MaxConnectorScale);
		RebuildConnectorMarker(*Node, Building);
	}
	RecordHistorySnapshot();
	return true;
}

bool AInteriorGenerator::DeleteRoom(const FString& RoomId)
{
	for (auto& Pair : RoomsByFloor)
	{
		TArray<AInteriorRoom*>& Rooms = Pair.Value.Rooms;
		for (int32 i = 0; i < Rooms.Num(); i++)
		{
			if (Rooms[i] && Rooms[i]->RoomId == RoomId)
			{
				Rooms[i]->Destroy();
				Rooms.RemoveAt(i);
				UsedRoomIds.Remove(RoomId);
				UE_LOG(LogTemp, Warning, TEXT("Deleted room/wall %s"), *RoomId);

				RecordHistorySnapshot();
				return true;
			}
		}
	}

	UE_LOG(LogTemp, Error, TEXT("DeleteRoom: '%s' not found"), *RoomId);
	return false;
}

bool AInteriorGenerator::ResizeRoom(const FString& RoomId, float NewWidth, float NewDepth, bool bRecordHistory)
{
	const AInteriorRoom* Room = GetRoomById(RoomId);
	if (!Room || Room->GetFootprint().IsEmpty()) return false;
	const FBox2D Bounds(Room->GetFootprint());
	const FVector2D Size(NewWidth, NewDepth);
	return ResizeRoomToBounds(RoomId, Bounds.GetCenter() - Size * 0.5, Size, bRecordHistory);
}

bool AInteriorGenerator::ResizeRoomToBounds(const FString& RoomId, FVector2D Position, FVector2D Size, bool bRecordHistory)
{
	const double NewWidth = Size.X, NewDepth = Size.Y;
	if (!FMath::IsFinite(Position.X) || !FMath::IsFinite(Position.Y)) return false;
	if (!FMath::IsFinite(NewWidth) || !FMath::IsFinite(NewDepth) || NewWidth < 0.f || NewDepth < 0.f)
	{
		return false;
	}
	for (auto& Pair : RoomsByFloor)
	{
		for (AInteriorRoom* Room : Pair.Value.Rooms)
		{
			if (!Room || Room->RoomId != RoomId)
			{
				continue;
			}

			const TArray<FVector2D>& OldFootprint = Room->GetFootprint();
			if (OldFootprint.Num() == 0)
			{
				return false;
			}

			FVector2D MinPoint(TNumericLimits<float>::Max(), TNumericLimits<float>::Max());
			FVector2D MaxPoint(-TNumericLimits<float>::Max(), -TNumericLimits<float>::Max());
			for (const FVector2D& Point : OldFootprint)
			{
				MinPoint.X = FMath::Min(MinPoint.X, Point.X);
				MinPoint.Y = FMath::Min(MinPoint.Y, Point.Y);
				MaxPoint.X = FMath::Max(MaxPoint.X, Point.X);
				MaxPoint.Y = FMath::Max(MaxPoint.Y, Point.Y);
			}

			const double OldWidth = MaxPoint.X - MinPoint.X;
			const double OldDepth = MaxPoint.Y - MinPoint.Y;
			const float MinSize = InteriorEditing::MinimumDimensionCm / (Generator ? Generator->GetScale() : 1.f);
			const bool bZeroX = OldWidth < KINDA_SMALL_NUMBER, bZeroY = OldDepth < KINDA_SMALL_NUMBER;
			if (Room->IsClosedLoop())
			{
				if (bZeroX || bZeroY || NewWidth < MinSize - UE_SMALL_NUMBER || NewDepth < MinSize - UE_SMALL_NUMBER) return false;
			}
			else
			{
				if ((bZeroX && !FMath::IsNearlyZero(NewWidth)) || (bZeroY && !FMath::IsNearlyZero(NewDepth)) ||
					(!bZeroX && NewWidth <= 0) || (!bZeroY && NewDepth <= 0) || FMath::Max(NewWidth, NewDepth) < MinSize - UE_SMALL_NUMBER) return false;
			}
			const double ScaleX = bZeroX ? 1.0 : NewWidth / OldWidth;
			const double ScaleY = bZeroY ? 1.0 : NewDepth / OldDepth;

			TArray<FVector2D> NewFootprint;
			NewFootprint.Reserve(OldFootprint.Num());
			for (const FVector2D& Point : OldFootprint)
			{
				NewFootprint.Add(Position + FVector2D((Point.X - MinPoint.X) * ScaleX, (Point.Y - MinPoint.Y) * ScaleY));
			}

			APolyBuilding* Building = Generator ? Generator->FindBuildingById(LoadedBuildingId) : nullptr;
			if (Building && !IsFootprintFullyInsidePolygon(NewFootprint, Building->GetFootprint(), Room->IsClosedLoop()))
			{
				UE_LOG(LogTemp, Error, TEXT("ResizeRoom: '%s' at %.1f x %.1f would extend outside the building's outline"), *RoomId, NewWidth, NewDepth);
				return false;
			}

			// Resize is a discrete per-press step (not a drag with its own release), so unlike
			// CommitRoomMove there's no separate "allowed mid-gesture" phase to speak of - each step
			// is checked and rejected immediately, same as the boundary check above.
			for (const AInteriorRoom* Other : Pair.Value.Rooms)
			{
				if (Other && Other != Room && DoFootprintsOverlap(NewFootprint, Room->IsClosedLoop(), Other->GetFootprint(), Other->IsClosedLoop(),
					OverlapToleranceWorldUnits / (Generator ? Generator->GetScale() : 1.f))) return false;
			}
			if (DoesFootprintBlockConnector(NewFootprint, Room->IsClosedLoop(), Pair.Key))
			{
				UE_LOG(LogTemp, Error, TEXT("ResizeRoom: '%s' at %.1f x %.1f would wall in an elevator/stairs/escalator"), *RoomId, NewWidth, NewDepth);
				return false;
			}

			if (!Room->ResizeFootprint(NewFootprint, /*bFitOpenings=*/true))
			{
				UE_LOG(LogTemp, Warning, TEXT("ResizeRoom: openings in '%s' would not fit on the resized walls"), *RoomId);
				return false;
			}
			UE_LOG(LogTemp, Warning, TEXT("Resized %s to %.1f x %.1f"), *RoomId, NewWidth, NewDepth);
			if (bRecordHistory) RecordHistorySnapshot();
			else NotifyNavigationLayoutChanged();
			return true;
		}
	}

	UE_LOG(LogTemp, Error, TEXT("ResizeRoom: '%s' not found"), *RoomId);
	return false;
}

bool AInteriorGenerator::DoesResizeStayInsideBuilding(const FString& RoomId, FVector2D Position, FVector2D Size) const
{
	// The same stretch of the footprint as ResizeRoomToBounds, and the same outline rule, without changing anything: the drag asks this for every
	// candidate size so the preview can stop at the wall instead of showing a room outside the building and refusing it on release.
	const AInteriorRoom* Room = GetRoomById(RoomId);
	if (!Room || Room->GetFootprint().IsEmpty() || !FMath::IsFinite(Position.X) || !FMath::IsFinite(Position.Y) || !FMath::IsFinite(Size.X) || !FMath::IsFinite(Size.Y)) return false;
	const TArray<FVector2D>& OldFootprint = Room->GetFootprint();
	const FBox2D Bounds(OldFootprint);
	const double OldWidth = Bounds.Max.X - Bounds.Min.X;
	const double OldDepth = Bounds.Max.Y - Bounds.Min.Y;
	const double ScaleX = OldWidth < KINDA_SMALL_NUMBER ? 1.0 : Size.X / OldWidth;
	const double ScaleY = OldDepth < KINDA_SMALL_NUMBER ? 1.0 : Size.Y / OldDepth;
	TArray<FVector2D> NewFootprint;
	NewFootprint.Reserve(OldFootprint.Num());
	for (const FVector2D& Point : OldFootprint)
	{
		NewFootprint.Add(Position + FVector2D((Point.X - Bounds.Min.X) * ScaleX, (Point.Y - Bounds.Min.Y) * ScaleY));
	}
	const APolyBuilding* Building = Generator ? Generator->FindBuildingById(LoadedBuildingId) : nullptr;
	return !Building || IsFootprintFullyInsidePolygon(NewFootprint, Building->GetFootprint(), Room->IsClosedLoop());
}

bool AInteriorGenerator::SetFloorName(int32 Level, const FString& NewName)
{
	FInteriorFloorInfo* Info = FloorInfoByLevel.Find(Level);
	const FString Clean = NewName.TrimStartAndEnd().Left(40);
	if (!Info || Info->Name == Clean) return false;
	Info->Name = Clean;
	RecordHistorySnapshot();
	return true;
}

const FInteriorUtility* AInteriorGenerator::FindUtility(const FString& Id) const
{
	return Utilities.FindByPredicate([&Id](const FInteriorUtility& Utility) { return Utility.Id == Id; });
}

FString AInteriorGenerator::AddUtility(int32 Level, const FString& Type, const FString& Name, FVector2D Position, FString* OutError)
{
	const auto Refuse = [OutError](const TCHAR* Why) { if (OutError) *OutError = Why; return FString(); };
	APolyBuilding* Building = Generator ? Generator->FindBuildingById(LoadedBuildingId) : nullptr;
	if (!Building) return Refuse(TEXT("Load a building's interior first."));
	if (!FloorInfoByLevel.Contains(Level)) return Refuse(TEXT("The building has no such floor."));
	if (!FMath::IsFinite(Position.X) || !FMath::IsFinite(Position.Y) || !InteriorGen_IsPointInPolygon(Position, Building->GetFootprint()))
		return Refuse(TEXT("A utility point has to be inside the building."));

	FInteriorUtility Utility;
	int32 Number = Utilities.Num() + 1;
	while (FindUtility(FString::Printf(TEXT("util-%d"), Number))) ++Number;
	Utility.Id = FString::Printf(TEXT("util-%d"), Number);
	Utility.Type = InteriorUtilityTypes::Normalize(Type);
	Utility.Name = Name.TrimStartAndEnd().Left(InteriorUtilityTypes::MaxNameLength);
	Utility.Level = Level;
	Utility.Position = Position;
	const FString Id = Utility.Id;
	Utilities.Add(MoveTemp(Utility));
	RecordHistorySnapshot();
	return Id;
}

bool AInteriorGenerator::MoveUtility(const FString& Id, FVector2D Position, FString* OutError)
{
	FInteriorUtility* Utility = Utilities.FindByPredicate([&Id](const FInteriorUtility& Item) { return Item.Id == Id; });
	if (!Utility) return false;
	APolyBuilding* Building = Generator ? Generator->FindBuildingById(LoadedBuildingId) : nullptr;
	if (!Building || !FMath::IsFinite(Position.X) || !FMath::IsFinite(Position.Y) || !InteriorGen_IsPointInPolygon(Position, Building->GetFootprint()))
	{
		if (OutError) *OutError = TEXT("A utility point has to be inside the building.");
		return false;
	}
	if (Utility->Position.Equals(Position, 1e-6)) return false;
	Utility->Position = Position;
	return true;
}

bool AInteriorGenerator::SetUtilityDetails(const FString& Id, const FString& Name, const FString& Type)
{
	FInteriorUtility* Utility = Utilities.FindByPredicate([&Id](const FInteriorUtility& Item) { return Item.Id == Id; });
	if (!Utility) return false;
	const FString NewName = Name.TrimStartAndEnd().Left(InteriorUtilityTypes::MaxNameLength);
	const FString NewType = InteriorUtilityTypes::Normalize(Type);
	if (Utility->Name == NewName && Utility->Type == NewType) return false;
	Utility->Name = NewName;
	Utility->Type = NewType;
	RecordHistorySnapshot();
	return true;
}

bool AInteriorGenerator::SetReferenceImage(int32 Level, FInteriorReferenceImage Image)
{
	if (!PreviewReferenceImage(Level, MoveTemp(Image))) return false;
	CommitReferenceImageEdit();
	return true;
}

bool AInteriorGenerator::PreviewReferenceImage(int32 Level, FInteriorReferenceImage Image)
{
	if (!FloorInfoByLevel.Contains(Level) || !InteriorReferenceImage::Normalize(Image)) return false;
	const FInteriorReferenceImage* Existing = ReferenceImages.Find(Level);
	if (Existing && *Existing == Image) return false;
	ReferenceImages.Add(Level, MoveTemp(Image));
	return true;
}

void AInteriorGenerator::CommitReferenceImageEdit()
{
	TGuardValue<bool> OnlyPictures(bRecordingReferenceImageEdit, true);
	RecordHistorySnapshot();
}

bool AInteriorGenerator::RemoveReferenceImage(int32 Level)
{
	if (ReferenceImages.Remove(Level) == 0) return false;
	CommitReferenceImageEdit();
	return true;
}

bool AInteriorGenerator::RemoveUtility(const FString& Id)
{
	if (Utilities.RemoveAll([&Id](const FInteriorUtility& Item) { return Item.Id == Id; }) == 0) return false;
	RecordHistorySnapshot();
	return true;
}

bool AInteriorGenerator::SetFloorOpen(int32 Level, bool bOpen)
{
	FInteriorFloorInfo* Info = FloorInfoByLevel.Find(Level);
	if (!Info || Info->bOpen == bOpen) return false;
	Info->bOpen = bOpen;
	if (APolyBuilding* Building = Generator ? Generator->FindBuildingById(LoadedBuildingId) : nullptr) Building->SetLevelOpen(Level, bOpen);
	RecordHistorySnapshot();
	return true;
}

AInteriorRoom* AInteriorGenerator::DuplicateRoomToFloor(const FString& RoomId, int32 TargetLevel, FString& OutError)
{
	OutError.Empty();
	const AInteriorRoom* Source = GetRoomById(RoomId);
	if (!Source)
	{
		OutError = TEXT("The room no longer exists.");
		return nullptr;
	}
	if (!FloorInfoByLevel.Contains(TargetLevel))
	{
		OutError = FString::Printf(TEXT("The building has no floor %s."), *LayoutValidation::LevelLabel(TargetLevel));
		return nullptr;
	}
	int32 SourceLevel = 0;
	for (const auto& Pair : RoomsByFloor)
	{
		if (Pair.Value.Rooms.Contains(Source)) { SourceLevel = Pair.Key; break; }
	}
	if (SourceLevel == TargetLevel)
	{
		OutError = TEXT("That is the floor the room is on.");
		return nullptr;
	}

	// The create functions work on the active floor: go there, make the copy, come back.
	const int32 PreviousFloor = ActiveFloor;
	SetActiveFloor(TargetLevel);
	AInteriorRoom* Copy = Source->IsClosedLoop()
		? CreateRoomFromFootprintWithTags(Source->GetFootprint(), FString(), Source->RoomName, Source->bIsPublic, Source->bRequiresKey, /*bAllowOverlap=*/false,
			OutError, Source->RoomTags, Source->RoomType, Source->GetOpenings(), Source->TransitPolicy)
		: CreateWallFromPoints(Source->GetFootprint(), FString(), OutError, Source->GetOpenings(), Source->RoomName);
	SetActiveFloor(PreviousFloor);
	return Copy;
}

bool AInteriorGenerator::CanMoveRoomVertex(const FString& RoomId, int32 VertexIndex, FVector2D NewPosition) const
{
	if (!FMath::IsFinite(NewPosition.X) || !FMath::IsFinite(NewPosition.Y)) return false;
	for (const auto& Pair : RoomsByFloor)
	{
		for (const AInteriorRoom* Room : Pair.Value.Rooms)
		{
			if (!Room || Room->RoomId != RoomId)
			{
				continue;
			}

			const TArray<FVector2D>& OldFootprint = Room->GetFootprint();
			if (!OldFootprint.IsValidIndex(VertexIndex)) return false;
			TArray<FVector2D> NewFootprint = OldFootprint;
			NewFootprint[VertexIndex] = NewPosition;

			// The same rules as drawing the room or wall in the first place, so a corner can never be dragged to a place that drawing it there would
			// have refused: no corners on top of each other, no crossing itself, inside the building, clear of other rooms and of lifts and stairs.
			const float Scale = Generator ? Generator->GetScale() : 1.f;
			const double MinEdge = (InteriorEditing::MinimumDimensionCm * 0.25) / FMath::Max(Scale, KINDA_SMALL_NUMBER);
			const int32 NumPoints = NewFootprint.Num();
			const int32 NumEdges = Room->IsClosedLoop() ? NumPoints : NumPoints - 1;
			for (int32 Edge = 0; Edge < NumEdges; ++Edge)
			{
				if (FVector2D::Distance(NewFootprint[Edge], NewFootprint[(Edge + 1) % NumPoints]) < MinEdge) return false;
			}
			if (Room->IsClosedLoop() ? InteriorGen_PolygonSelfIntersects(NewFootprint) : InteriorGen_WallSelfIntersects(NewFootprint)) return false;

			const APolyBuilding* Building = Generator ? Generator->FindBuildingById(LoadedBuildingId) : nullptr;
			if (Building && !IsFootprintFullyInsidePolygon(NewFootprint, Building->GetFootprint(), Room->IsClosedLoop())) return false;
			for (const AInteriorRoom* Other : Pair.Value.Rooms)
			{
				if (Other && Other != Room && DoFootprintsOverlap(NewFootprint, Room->IsClosedLoop(), Other->GetFootprint(), Other->IsClosedLoop(),
					OverlapToleranceWorldUnits / FMath::Max(Scale, KINDA_SMALL_NUMBER))) return false;
			}
			return !DoesFootprintBlockConnector(NewFootprint, Room->IsClosedLoop(), Pair.Key);
		}
	}
	return false;
}

bool AInteriorGenerator::MoveRoomVertex(const FString& RoomId, int32 VertexIndex, FVector2D NewPosition, bool bRecordHistory)
{
	for (auto& Pair : RoomsByFloor)
	{
		for (AInteriorRoom* Room : Pair.Value.Rooms)
		{
			if (!Room || Room->RoomId != RoomId)
			{
				continue;
			}
			if (!Room->GetFootprint().IsValidIndex(VertexIndex)) return false;
			if (Room->GetFootprint()[VertexIndex].Equals(NewPosition, 1e-6)) return true;
			if (!CanMoveRoomVertex(RoomId, VertexIndex, NewPosition)) return false;

			TArray<FVector2D> NewFootprint = Room->GetFootprint();
			NewFootprint[VertexIndex] = NewPosition;
			// Doors and windows slide along with their wall; false when they no longer fit on it.
			if (!Room->ResizeFootprint(NewFootprint, /*bFitOpenings=*/true)) return false;
			UE_LOG(LogTemp, Warning, TEXT("Moved corner %d of %s to (%.1f, %.1f)"), VertexIndex, *RoomId, NewPosition.X, NewPosition.Y);
			if (bRecordHistory) RecordHistorySnapshot();
			else NotifyNavigationLayoutChanged();
			return true;
		}
	}
	return false;
}

bool AInteriorGenerator::RotateRoom(const FString& RoomId, float DeltaDegrees)
{
	for (auto& Pair : RoomsByFloor)
	{
		for (AInteriorRoom* Room : Pair.Value.Rooms)
		{
			if (!Room || Room->RoomId != RoomId)
			{
				continue;
			}

			const TArray<FVector2D>& OldFootprint = Room->GetFootprint();
			if (OldFootprint.Num() == 0)
			{
				return false;
			}

			FVector2D MinPoint(TNumericLimits<float>::Max(), TNumericLimits<float>::Max());
			FVector2D MaxPoint(-TNumericLimits<float>::Max(), -TNumericLimits<float>::Max());
			for (const FVector2D& Point : OldFootprint)
			{
				MinPoint.X = FMath::Min(MinPoint.X, Point.X);
				MinPoint.Y = FMath::Min(MinPoint.Y, Point.Y);
				MaxPoint.X = FMath::Max(MaxPoint.X, Point.X);
				MaxPoint.Y = FMath::Max(MaxPoint.Y, Point.Y);
			}
			const FVector2D Center = (MinPoint + MaxPoint) * 0.5f;

			const float Radians = FMath::DegreesToRadians(DeltaDegrees);
			const float CosA = FMath::Cos(Radians);
			const float SinA = FMath::Sin(Radians);

			TArray<FVector2D> NewFootprint;
			NewFootprint.Reserve(OldFootprint.Num());
			for (const FVector2D& Point : OldFootprint)
			{
				const FVector2D Offset = Point - Center;
				NewFootprint.Add(Center + FVector2D(
					Offset.X * CosA - Offset.Y * SinA,
					Offset.X * SinA + Offset.Y * CosA));
			}

			APolyBuilding* Building = Generator ? Generator->FindBuildingById(LoadedBuildingId) : nullptr;
			if (Building && !IsFootprintFullyInsidePolygon(NewFootprint, Building->GetFootprint(), Room->IsClosedLoop()))
			{
				// Silently rejected, not logged as an error - this is called every tick while a
				// rotation key is held, so hitting the building's edge shouldn't spam the log.
				return false;
			}

			for (const AInteriorRoom* Other : Pair.Value.Rooms)
			{
				if (Other && Other != Room && DoFootprintsOverlap(NewFootprint, Room->IsClosedLoop(), Other->GetFootprint(), Other->IsClosedLoop(), OverlapToleranceWorldUnits / (Generator ? Generator->GetScale() : 1.f)))
				{
					// Same "no log spam" reasoning as the containment check above.
					return false;
				}
			}

			Room->ResizeFootprint(NewFootprint);
			NotifyNavigationLayoutChanged();
			return true;
		}
	}

	return false;
}

bool AInteriorGenerator::CommitRoomRotation(const FString& RoomId, const TArray<FVector2D>& FallbackFootprint)
{
	for (auto& Pair : RoomsByFloor)
	{
		for (AInteriorRoom* Room : Pair.Value.Rooms)
		{
			if (!Room || Room->RoomId != RoomId)
			{
				continue;
			}

			// Boundary and room/wall overlap are already enforced every tick by RotateRoom itself, so
			// unlike CommitRoomMove there's nothing to re-check there. Connectors are the one thing
			// RotateRoom intentionally allows passing through mid-gesture - checked only here, once the
			// rotation key is released, mirroring CommitRoomMove's connector check for a drag.
			if (DoesFootprintBlockConnector(Room->GetFootprint(), Room->IsClosedLoop(), Pair.Key))
			{
				Room->ResizeFootprint(FallbackFootprint);
				NotifyNavigationLayoutChanged();
				UE_LOG(LogTemp, Warning, TEXT("CommitRoomRotation: '%s' would wall in an elevator/stairs/escalator - reverted to its position before the rotation"), *RoomId);
				return false;
			}
			RecordHistorySnapshot();
			return true;
		}
	}

	return false;
}

bool AInteriorGenerator::MoveRoom(const FString& RoomId, const TArray<FVector2D>& NewFootprint)
{
	for (auto& Pair : RoomsByFloor)
	{
		for (AInteriorRoom* Room : Pair.Value.Rooms)
		{
			if (!Room || Room->RoomId != RoomId)
			{
				continue;
			}

			// Enforced every call (i.e. every frame of a drag, not just when it's released) - the
			// room should never even momentarily sit outside the building, unlike overlapping another
			// room/wall, which is only rejected once the drag ends (see CommitRoomMove). A rejected
			// move is simply not applied, so the room stays at its last valid position instead of
			// following the cursor past the wall - no other feedback needed for a live drag.
			APolyBuilding* Building = Generator ? Generator->FindBuildingById(LoadedBuildingId) : nullptr;
			if (Building && !IsFootprintFullyInsidePolygon(NewFootprint, Building->GetFootprint(), Room->IsClosedLoop()))
			{
				return false;
			}

			Room->ResizeFootprint(NewFootprint);
			NotifyNavigationLayoutChanged();
			return true;
		}
	}

	return false;
}

bool AInteriorGenerator::NudgeFootprintClear(TArray<FVector2D>& Footprint, bool bClosed, const FString& IgnoreRoomId, FString* OutBlockerName) const
{
	const FInteriorRoomList* RoomList = RoomsByFloor.Find(ActiveFloor);
	if (!RoomList || Footprint.Num() < 2) return false;
	const float Scale = FMath::Max(Generator ? Generator->GetScale() : 1.f, KINDA_SMALL_NUMBER);
	const float Tolerance = OverlapToleranceWorldUnits / Scale;
	const APolyBuilding* Building = Generator ? Generator->FindBuildingById(LoadedBuildingId) : nullptr;

	// The first room or wall that is in the way, or null.
	const auto Blocker = [&](const TArray<FVector2D>& Candidate) -> const AInteriorRoom*
	{
		for (const AInteriorRoom* Other : RoomList->Rooms)
		{
			if (Other && Other->RoomId != IgnoreRoomId && DoFootprintsOverlap(Candidate, bClosed, Other->GetFootprint(), Other->IsClosedLoop(), Tolerance)) return Other;
		}
		return nullptr;
	};
	const auto IsFree = [&](const TArray<FVector2D>& Candidate)
	{
		return !Blocker(Candidate) && (!Building || IsFootprintFullyInsidePolygon(Candidate, Building->GetFootprint(), bClosed))
			&& !DoesFootprintBlockConnector(Candidate, bClosed, ActiveFloor);
	};
	if (IsFree(Footprint)) return true;

	// Pushes the shape clear of one blocker along an axis, so it ends up touching it (a shared wall), whichever way is the shortest first.
	const auto Moved = [](const TArray<FVector2D>& Shape, FVector2D Offset)
	{
		TArray<FVector2D> Result = Shape;
		for (FVector2D& Point : Result) Point += Offset;
		return Result;
	};
	const auto Pushes = [&](const TArray<FVector2D>& Shape, const AInteriorRoom* In)
	{
		const FBox2D Mine(Shape), Theirs(In->GetFootprint());
		TArray<FVector2D> Offsets = {
			FVector2D(Theirs.Max.X - Mine.Min.X, 0), FVector2D(Theirs.Min.X - Mine.Max.X, 0),
			FVector2D(0, Theirs.Max.Y - Mine.Min.Y), FVector2D(0, Theirs.Min.Y - Mine.Max.Y) };
		Offsets.Sort([](const FVector2D& A, const FVector2D& B) { return A.SizeSquared() < B.SizeSquared(); });
		return Offsets;
	};

	// The shortest way out: try each push of the first blocker; if another room is then in the way, push again from there (a second round).
	TArray<FVector2D> Best;
	double BestLength = TNumericLimits<double>::Max();
	const AInteriorRoom* FirstBlocker = Blocker(Footprint);
	// No room or wall is in the way: the shape sticks out of the building or lies on a lift or stairs, and there is nothing to push it clear of.
	if (!FirstBlocker) return false;
	for (const FVector2D& First : Pushes(Footprint, FirstBlocker))
	{
		const TArray<FVector2D> AfterFirst = Moved(Footprint, First);
		if (IsFree(AfterFirst))
		{
			if (First.Size() < BestLength) { BestLength = First.Size(); Best = AfterFirst; }
			continue;
		}
		if (const AInteriorRoom* Second = Blocker(AfterFirst))
		{
			for (const FVector2D& Next : Pushes(AfterFirst, Second))
			{
				const TArray<FVector2D> AfterSecond = Moved(AfterFirst, Next);
				if (IsFree(AfterSecond) && (First + Next).Size() < BestLength) { BestLength = (First + Next).Size(); Best = AfterSecond; }
			}
		}
	}
	if (Best.IsEmpty()) return false;
	if (OutBlockerName && FirstBlocker) *OutBlockerName = FirstBlocker->RoomName.IsEmpty() ? FirstBlocker->RoomId : FirstBlocker->RoomName;
	Footprint = Best;
	return true;
}

bool AInteriorGenerator::CommitRoomMove(const FString& RoomId, const TArray<FVector2D>& FallbackFootprint, bool bNudgeToFreeSpot, FString* OutNudgedBeside)
{
	for (auto& Pair : RoomsByFloor)
	{
		TArray<AInteriorRoom*>& Rooms = Pair.Value.Rooms;
		for (AInteriorRoom* Room : Rooms)
		{
			if (!Room || Room->RoomId != RoomId)
			{
				continue;
			}

			// Overlap is allowed while a room is being dragged around (see MoveRoom) - only checked
			// once, here, when the drag ends. If it landed on top of another room/wall, revert to
			// where it was before the drag started rather than leaving it overlapping.
			for (const AInteriorRoom* Other : Rooms)
			{
				if (!Other || Other == Room)
				{
					continue;
				}

				if (DoFootprintsOverlap(Room->GetFootprint(), Room->IsClosedLoop(), Other->GetFootprint(), Other->IsClosedLoop(), OverlapToleranceWorldUnits / (Generator ? Generator->GetScale() : 1.f)))
				{
					// Dropped on another room: with bNudgeToFreeSpot the room goes to the nearest spot beside it instead of back to where it was.
					TArray<FVector2D> Nudged = Room->GetFootprint();
					if (bNudgeToFreeSpot && NudgeFootprintClear(Nudged, Room->IsClosedLoop(), RoomId, OutNudgedBeside) && Room->ResizeFootprint(Nudged))
					{
						NotifyNavigationLayoutChanged();
						RecordHistorySnapshot();
						return true;
					}
					Room->ResizeFootprint(FallbackFootprint);
					NotifyNavigationLayoutChanged();
					UE_LOG(LogTemp, Warning, TEXT("CommitRoomMove: '%s' would overlap '%s' - reverted to its position before the drag"), *RoomId, *Other->RoomId);
					return false;
				}
			}

			// Same "allowed while dragging, checked only on release" treatment as the overlap check
			// above.
			if (DoesFootprintBlockConnector(Room->GetFootprint(), Room->IsClosedLoop(), Pair.Key))
			{
				Room->ResizeFootprint(FallbackFootprint);
				NotifyNavigationLayoutChanged();
				UE_LOG(LogTemp, Warning, TEXT("CommitRoomMove: '%s' would wall in an elevator/stairs/escalator - reverted to its position before the drag"), *RoomId);
				return false;
			}

			RecordHistorySnapshot();
			return true;
		}
	}

	return false;
}

bool AInteriorGenerator::FindSnapOffset(int32 Level, const TArray<FVector2D>& Footprint, const FString& RoomIdToExclude, float ToleranceFootprintUnits, FVector2D& OutSnapOffset) const
{
	const FInteriorRoomList* RoomList = RoomsByFloor.Find(Level);
	if (!RoomList)
	{
		return false;
	}

	float BestDistSq = ToleranceFootprintUnits * ToleranceFootprintUnits;
	bool bFound = false;

	// Checking against the closest point on each edge - not just each vertex - covers snapping to
	// the middle of a wall as well as a corner; a vertex is just the case where that closest point
	// happens to land on an edge's own endpoint, so this subsumes a vertex-only check. Shared by
	// every candidate shape below (other rooms/walls, and the building's own outline).
	auto CheckAgainstEdges = [&](const TArray<FVector2D>& CandidateFootprint, bool bCandidateClosed)
	{
		const int32 NumCandidate = CandidateFootprint.Num();
		if (NumCandidate < 2)
		{
			return;
		}

		const int32 NumEdgesCandidate = bCandidateClosed ? NumCandidate : NumCandidate - 1;
		for (const FVector2D& MyVertex : Footprint)
		{
			for (int32 i = 0; i < NumEdgesCandidate; i++)
			{
				const FVector2D& EdgeA = CandidateFootprint[i];
				const FVector2D& EdgeB = CandidateFootprint[(i + 1) % NumCandidate];
				const FVector2D ClosestPoint = ClosestPointOnSegment2D(MyVertex, EdgeA, EdgeB);

				const float DistSq = FVector2D::DistSquared(MyVertex, ClosestPoint);
				if (DistSq < BestDistSq)
				{
					BestDistSq = DistSq;
					OutSnapOffset = ClosestPoint - MyVertex;
					bFound = true;
				}
			}
		}
	};

	for (const AInteriorRoom* Other : RoomList->Rooms)
	{
		if (Other && Other->RoomId != RoomIdToExclude)
		{
			CheckAgainstEdges(Other->GetFootprint(), Other->IsClosedLoop());
		}
	}

	// The building's own outline - always closed, and in the same pre-scale/pre-offset footprint
	// units as everything else here (see InteriorGen_IsPointInPolygon's callers elsewhere in this file for the
	// same assumption).
	if (Generator)
	{
		if (const APolyBuilding* Building = Generator->FindBuildingById(LoadedBuildingId))
		{
			CheckAgainstEdges(Building->GetFootprint(), true);
		}
	}

	return bFound;
}

FString AInteriorGenerator::AddDoorToRoom(const FString& RoomId, int32 EdgeIndex, float OffsetWorldUnits)
{
	for (auto& Pair : RoomsByFloor)
	{
		for (AInteriorRoom* Room : Pair.Value.Rooms)
		{
			if (!Room || Room->RoomId != RoomId)
			{
				continue;
			}

			// A door only makes sense on a closed room - it has no enclosed space (and so no
			// defined size) to lead into otherwise. Refuse on an open wall.
			if (!Room->IsClosedLoop())
			{
				UE_LOG(LogTemp, Error, TEXT("AddDoorToRoom: '%s' is an open wall, not a closed room - doors can only go on closed rooms"), *RoomId);
				return FString();
			}

			constexpr float NewDoorWidth = 90.f;

			// Refuse to stack a door on top of one that's already on this edge (e.g. a stray
			// "add door" click landing back on a door someone just dragged there) - without this,
			// the new opening would silently coexist with the old one: NativePaint only draws the
			// first opening it finds per edge, so the earlier door would keep rendering while the
			// new one sat there invisible, only surfacing after the visible one got deleted.
			for (const FInteriorOpening& Existing : Room->GetOpenings())
			{
				if (Existing.EdgeIndex != EdgeIndex)
				{
					continue;
				}

				const bool bOverlaps = OffsetWorldUnits < Existing.Offset + Existing.Width && Existing.Offset < OffsetWorldUnits + NewDoorWidth;
				if (bOverlaps)
				{
					UE_LOG(LogTemp, Error, TEXT("AddDoorToRoom: '%s' edge %d already has door '%s' near that position"), *RoomId, EdgeIndex, *Existing.Id);
					return FString();
				}
			}

			FInteriorOpening Opening;
			Opening.Id = FindUnusedOpeningId(Room->GetOpenings(), RoomId + TEXT("-D"), Room->GetOpenings().Num() + 1);
			Opening.Type = EInteriorOpeningType::Door;
			Opening.EdgeIndex = EdgeIndex;
			Opening.Offset = OffsetWorldUnits;
			Opening.Width = NewDoorWidth;
			Opening.Height = 210.f;
			// InputId is the door's own room - always known, never user-edited. A new door leads to the corridor (the building's
			// walkable space outside the rooms) until it is set to another room in the door's properties.
			Opening.InputId = RoomId;
			Opening.ConnectsTo = TEXT("corridor");

			Room->AddOpening(Opening);
			UE_LOG(LogTemp, Warning, TEXT("Added door %s to %s edge %d"), *Opening.Id, *RoomId, EdgeIndex);

			RecordHistorySnapshot();
			return Opening.Id;
		}
	}

	UE_LOG(LogTemp, Error, TEXT("AddDoorToRoom: '%s' not found"), *RoomId);
	return FString();
}

bool AInteriorGenerator::DeleteDoor(const FString& RoomId, const FString& DoorId)
{
	for (auto& Pair : RoomsByFloor)
	{
		for (AInteriorRoom* Room : Pair.Value.Rooms)
		{
			if (!Room || Room->RoomId != RoomId)
			{
				continue;
			}

			for (const FInteriorOpening& Opening : Room->GetOpenings())
			{
				if (Opening.Id == DoorId)
				{
					Room->RemoveOpening(DoorId);
					UE_LOG(LogTemp, Warning, TEXT("Deleted door %s from %s"), *DoorId, *RoomId);

					RecordHistorySnapshot();
					return true;
				}
			}

			UE_LOG(LogTemp, Error, TEXT("DeleteDoor: '%s' has no door '%s'"), *RoomId, *DoorId);
			return false;
		}
	}

	UE_LOG(LogTemp, Error, TEXT("DeleteDoor: room '%s' not found"), *RoomId);
	return false;
}

bool AInteriorGenerator::MoveDoor(const FString& RoomId, const FString& DoorId, float NewOffsetWorldUnits)
{
	for (auto& Pair : RoomsByFloor)
	{
		for (AInteriorRoom* Room : Pair.Value.Rooms)
		{
			if (!Room || Room->RoomId != RoomId)
			{
				continue;
			}

			for (const FInteriorOpening& Opening : Room->GetOpenings())
			{
				if (Opening.Id == DoorId)
				{
					if (FMath::IsNearlyEqual(Opening.Offset, NewOffsetWorldUnits)) return true;
					Room->MoveOpening(DoorId, NewOffsetWorldUnits);
					NotifyNavigationLayoutChanged();
					return true;
				}
			}
			return false;
		}
	}

	return false;
}

bool AInteriorGenerator::GetDoorOpening(const FString& RoomId, const FString& DoorId, FInteriorOpening& OutOpening) const
{
	for (const auto& Pair : RoomsByFloor)
	{
		for (const AInteriorRoom* Room : Pair.Value.Rooms)
		{
			if (!Room || Room->RoomId != RoomId)
			{
				continue;
			}

			for (const FInteriorOpening& Opening : Room->GetOpenings())
			{
				if (Opening.Id == DoorId)
				{
					OutOpening = Opening;
					return true;
				}
			}
			return false;
		}
	}

	return false;
}

bool AInteriorGenerator::SetDoorConnectsTo(const FString& RoomId, const FString& DoorId, const FString& NewConnectsTo)
{
	for (auto& Pair : RoomsByFloor)
	{
		for (AInteriorRoom* Room : Pair.Value.Rooms)
		{
			if (!Room || Room->RoomId != RoomId)
			{
				continue;
			}

			for (const FInteriorOpening& Opening : Room->GetOpenings())
			{
				if (Opening.Id == DoorId)
				{
					Room->SetOpeningConnectsTo(DoorId, NewConnectsTo);

					RecordHistorySnapshot();
					return true;
				}
			}
			return false;
		}
	}

	return false;
}

bool AInteriorGenerator::IsRoomNameTaken(const FString& Name) const
{
	for (const auto& Pair : RoomsByFloor)
	{
		for (const AInteriorRoom* Other : Pair.Value.Rooms)
		{
			if (Other && Other->RoomName == Name)
			{
				return true;
			}
		}
	}
	return false;
}

FString AInteriorGenerator::MakeUniqueRoomName(const FString& Desired) const
{
	if (!IsRoomNameTaken(Desired))
	{
		return Desired;
	}

	// A copy of "Room (2)" counts on from its own bracket ("Room (3)"); anything else gets "(1)" after the whole name ("Lobby 14" -> "Lobby 14 (1)").
	FString Base = Desired;
	int32 Number = 1;
	if (Desired.EndsWith(TEXT(")")))
	{
		int32 Open = INDEX_NONE;
		Desired.FindLastChar(TEXT('('), Open);
		const FString Digits = Open == INDEX_NONE ? FString() : Desired.Mid(Open + 1, Desired.Len() - Open - 2);
		if (Open > 0 && Digits.Len() >= 1 && Digits.Len() <= 9 && Digits.IsNumeric() && !Digits.Contains(TEXT("-")) && !Digits.Contains(TEXT(".")) && !Digits.Contains(TEXT("+")))
		{
			Base = Desired.Left(Open).TrimEnd();
			Number = FCString::Atoi(*Digits) + 1;
		}
	}
	const FString Prefix = Base + TEXT(" (");

	FString Candidate;
	do
	{
		Candidate = Prefix + FString::FromInt(Number++) + TEXT(")");
	} while (IsRoomNameTaken(Candidate));
	return Candidate;
}

bool AInteriorGenerator::SetRoomName(const FString& RoomId, const FString& NewName)
{
	// Names (not just ids) need to be unique building-wide - the door ConnectsTo dropdown and
	// SetSelectedDoorConnectsTo resolve a room purely by its current name, so two rooms/walls
	// sharing a name would make that lookup ambiguous.
	for (const auto& Pair : RoomsByFloor)
	{
		for (const AInteriorRoom* Other : Pair.Value.Rooms)
		{
			if (Other && Other->RoomId != RoomId && Other->RoomName == NewName)
			{
				UE_LOG(LogTemp, Error, TEXT("SetRoomName: '%s' is already used by '%s'"), *NewName, *Other->RoomId);
				return false;
			}
		}
	}

	for (auto& Pair : RoomsByFloor)
	{
		for (AInteriorRoom* Room : Pair.Value.Rooms)
		{
			if (!Room || Room->RoomId != RoomId)
			{
				continue;
			}

			Room->RoomName = NewName;
			UE_LOG(LogTemp, Warning, TEXT("Renamed %s to '%s'"), *RoomId, *NewName);
			RecordHistorySnapshot();
			return true;
		}
	}

	UE_LOG(LogTemp, Error, TEXT("SetRoomName: '%s' not found"), *RoomId);
	return false;
}

bool AInteriorGenerator::SetRoomTags(const FString& RoomId, const TArray<FString>& InTags)
{
	AInteriorRoom* Room = GetRoomById(RoomId);
	if (!Room || !Room->IsClosedLoop()) return false;
	const TArray<FString> Normalized = NavigationSearch::NormalizeTags(InTags);
	if (Room->RoomTags != Normalized)
	{
		Room->RoomTags = Normalized;
		RecordHistorySnapshot();
	}
	return true;
}

TArray<FString> AInteriorGenerator::GetRoomTags(const FString& RoomId) const
{
	const AInteriorRoom* Room = GetRoomById(RoomId);
	return Room ? Room->RoomTags : TArray<FString>();
}

namespace
{
	// The width of a door in the outer wall, and how close another building's wall must be to count as next to this one (metres).
	constexpr float EntranceWidthWorldUnits = 240.f;
	constexpr float AdjacentReachMetres = 1.5f;
}

void AInteriorGenerator::RefreshMirroredEntrances()
{
	AllEntrances = Entrances;
	if (Generator && !LoadedBuildingId.IsEmpty())
	{
		AllEntrances.Append(Generator->GetMirroredEntrances(LoadedBuildingId));
	}
}

const FInteriorEntrance* AInteriorGenerator::FindEntranceById(const FString& Id, const FString* SourceBuildingId) const
{
	const FInteriorEntrance* Match = nullptr;
	for (const auto& Entrance : AllEntrances)
	{
		if (Entrance.Id != Id || (SourceBuildingId && Entrance.SourceBuildingId != *SourceBuildingId)) continue;
		if (Match) return nullptr;
		Match = &Entrance;
	}
	return Match;
}

FString AInteriorGenerator::AddEntranceAtPoint(const FVector2D& FootprintPoint, float ToleranceFootprintUnits, FString& OutError)
{
	OutError.Empty();
	APolyBuilding* Building = (!LoadedBuildingId.IsEmpty() && Generator) ? Generator->FindBuildingById(LoadedBuildingId) : nullptr;
	if (!Building)
	{
		OutError = TEXT("No building interior is currently loaded.");
		return FString();
	}
	const float Scale = Generator->GetScale();
	const float UnitsPerMetre = 100.f / Scale;
	const TArray<FVector2D>& Outline = Building->GetFootprint();

	// The nearest point of the outline.
	int32 Edge = INDEX_NONE;
	float Along = 0.f, EdgeLength = 0.f, Nearest = TNumericLimits<float>::Max();
	for (int32 i = 0; i < Outline.Num(); ++i)
	{
		const FVector2D& A = Outline[i];
		const FVector2D& B = Outline[(i + 1) % Outline.Num()];
		const float Length = static_cast<float>(FVector2D::Distance(A, B));
		if (Length < KINDA_SMALL_NUMBER)
		{
			continue;
		}
		const FVector2D Direction = (B - A) / Length;
		const float T = FMath::Clamp(static_cast<float>(FVector2D::DotProduct(FootprintPoint - A, Direction)), 0.f, Length);
		const float Distance = static_cast<float>(FVector2D::Distance(FootprintPoint, A + Direction * T));
		if (Distance < Nearest)
		{
			Nearest = Distance;
			Edge = i;
			Along = T;
			EdgeLength = Length;
		}
	}
	if (Edge == INDEX_NONE || Nearest > FMath::Max(ToleranceFootprintUnits, 0.3f * UnitsPerMetre))
	{
		OutError = TEXT("Click on the building's outer wall to add a door there.");
		return FString();
	}

	const float Width = EntranceWidthWorldUnits / Scale;
	if (EdgeLength < Width + 0.2f * UnitsPerMetre)
	{
		OutError = TEXT("That stretch of wall is too short for a door.");
		return FString();
	}
	const float Start = FMath::Clamp(Along - Width * 0.5f, 0.1f * UnitsPerMetre, EdgeLength - Width - 0.1f * UnitsPerMetre);

	// Not on top of another door on this floor, from this building or a neighbour's mirrored one.
	for (const FInteriorEntrance& Existing : AllEntrances)
	{
		if (Existing.Level == ActiveFloor && Existing.EdgeIndex == Edge && Start < (Existing.Offset + Existing.Width) / Scale && Existing.Offset / Scale < Start + Width)
		{
			OutError = TEXT("There is already a door there.");
			return FString();
		}
	}

	// Along the span of the door, which other building's wall is next to this one? (Buildings share one footprint space once each is
	// shifted by its own offset.)
	const FVector2D EdgeStart = Outline[Edge];
	const FVector2D EdgeDirection = (Outline[(Edge + 1) % Outline.Num()] - EdgeStart).GetSafeNormal();
	const float Reach = AdjacentReachMetres * UnitsPerMetre;
	TSet<FString> Neighbours;
	int32 Samples = 0, Next = 0;
	for (float T = 0.f; T <= Width + KINDA_SMALL_NUMBER; T += FMath::Max(Width / 8.f, 0.05f * UnitsPerMetre))
	{
		++Samples;
		const FVector2D Point = EdgeStart + EdgeDirection * (Start + T);
		FString Closest;
		float ClosestDistance = Reach;
		for (const APolyBuilding* Other : Generator->GetAllBuildings())
		{
			if (!Other || Other == Building || Other->BuildingId == LoadedBuildingId)
			{
				continue;
			}
			const TArray<FVector2D>& Theirs = Other->GetFootprint();
			for (int32 i = 0; i < Theirs.Num(); ++i)
			{
				const FVector2D A = Theirs[i] + Other->BuildingOffset - Building->BuildingOffset;
				const FVector2D B = Theirs[(i + 1) % Theirs.Num()] + Other->BuildingOffset - Building->BuildingOffset;
				const float Distance = InteriorGen_DistancePointToSegment2D(Point, A, B);
				if (Distance <= ClosestDistance)
				{
					ClosestDistance = Distance;
					Closest = Other->BuildingId;
				}
			}
		}
		if (!Closest.IsEmpty())
		{
			++Next;
			Neighbours.Add(Closest);
		}
	}

	if (Next == 0)
	{
		// Away from every neighbour: the way out.
		if (ActiveFloor != 1)
		{
			OutError = TEXT("A main door (the way out of the building) can only be on the ground floor.");
			return FString();
		}
		FInteriorEntrance Door;
		Door.Id = FString::Printf(TEXT("%s-EN%02d"), *LoadedBuildingId, Entrances.Num() + 1);
		while (Entrances.ContainsByPredicate([&Door](const FInteriorEntrance& E) { return E.Id == Door.Id; }))
		{
			Door.Id += TEXT("x");
		}
		Door.Kind = EInteriorEntranceKind::Main;
		Door.Level = 1;
		Door.EdgeIndex = Edge;
		Door.Offset = Start * Scale;
		Door.Width = EntranceWidthWorldUnits;
		Entrances.Add(Door);
		RefreshMirroredEntrances();
		Generator->SetInteriorDataForBuilding(LoadedBuildingId, SerializeCurrentInterior());
		RecordHistorySnapshot();
		return Door.Id;
	}

	if (Next < Samples || Neighbours.Num() != 1)
	{
		OutError = Neighbours.Num() > 1
			? TEXT("That spot is next to more than one building. Put the door where it is next to just one.")
			: TEXT("A door has to be wholly where the two walls meet (a link door) or wholly away from every neighbour (a main door).");
		return FString();
	}

	// Wholly on the shared wall: a door to that building, which must have this floor and room for the matching door.
	const FString NeighbourId = *Neighbours.CreateConstIterator();
	const APolyBuilding* Neighbour = Generator->FindBuildingById(NeighbourId);
	if (!Neighbour || !Neighbour->HasLevel(ActiveFloor))
	{
		OutError = FString::Printf(TEXT("%s has no floor %s, so there is nothing to connect to here."), *NeighbourId, *LayoutValidation::LevelLabel(ActiveFloor));
		return FString();
	}
	if (!InteriorEntrances::AreElevationsAligned(Building->GetLevelBaseZ(ActiveFloor), Neighbour->GetLevelBaseZ(ActiveFloor)))
	{
		OutError = FString::Printf(TEXT("Floor %s in %s is at a different height, so the doors cannot connect."), *LayoutValidation::LevelLabel(ActiveFloor), *NeighbourId);
		return FString();
	}
	FInteriorEntrance Link;
	Link.Id = FString::Printf(TEXT("%s-EN%02d"), *LoadedBuildingId, Entrances.Num() + 1);
	while (Entrances.ContainsByPredicate([&Link](const FInteriorEntrance& E) { return E.Id == Link.Id; }))
	{
		Link.Id += TEXT("x");
	}
	Link.Kind = EInteriorEntranceKind::Link;
	Link.Level = ActiveFloor;
	Link.EdgeIndex = Edge;
	Link.Offset = Start * Scale;
	Link.Width = EntranceWidthWorldUnits;
	Link.ConnectsTo = NeighbourId;

	FInteriorEntrance Mirror;
	if (!Generator->MakeMirrorOfEntrance(LoadedBuildingId, Link, NeighbourId, Mirror))
	{
		OutError = FString::Printf(TEXT("%s has no stretch of wall long enough for the matching door."), *NeighbourId);
		return FString();
	}
	const FString MirrorError = FString::Printf(TEXT("%s already has a door at the matching spot."), *NeighbourId);
	for (const TArray<FInteriorEntrance>& Theirs : { Generator->GetStoredEntrances(NeighbourId), Generator->GetMirroredEntrances(NeighbourId) })
	{
		for (const FInteriorEntrance& Existing : Theirs)
		{
			if (Existing.Level == Mirror.Level && Existing.EdgeIndex == Mirror.EdgeIndex && Mirror.Offset < Existing.Offset + Existing.Width && Existing.Offset < Mirror.Offset + Mirror.Width)
			{
				OutError = MirrorError;
				return FString();
			}
		}
	}

	Entrances.Add(Link);
	RefreshMirroredEntrances();
	Generator->SetInteriorDataForBuilding(LoadedBuildingId, SerializeCurrentInterior());
	RecordHistorySnapshot();
	return Link.Id;
}

const FInteriorEntrance* AInteriorGenerator::FindEntranceNear(const FVector2D& FootprintPoint, float ToleranceFootprintUnits) const
{
	const APolyBuilding* Building = (!LoadedBuildingId.IsEmpty() && Generator) ? Generator->FindBuildingById(LoadedBuildingId) : nullptr;
	if (!Building)
	{
		return nullptr;
	}
	const float Scale = Generator->GetScale();
	const TArray<FVector2D>& Outline = Building->GetFootprint();
	const FInteriorEntrance* Best = nullptr;
	float BestDistance = ToleranceFootprintUnits;
	for (const FInteriorEntrance& Entrance : AllEntrances)
	{
		if (Entrance.Level != ActiveFloor || !Outline.IsValidIndex(Entrance.EdgeIndex))
		{
			continue;
		}
		const FVector2D A = Outline[Entrance.EdgeIndex];
		const FVector2D Direction = (Outline[(Entrance.EdgeIndex + 1) % Outline.Num()] - A).GetSafeNormal();
		const float Distance = InteriorGen_DistancePointToSegment2D(FootprintPoint, A + Direction * (Entrance.Offset / Scale), A + Direction * ((Entrance.Offset + Entrance.Width) / Scale));
		if (Distance <= BestDistance)
		{
			BestDistance = Distance;
			Best = &Entrance;
		}
	}
	return Best;
}

bool AInteriorGenerator::RemoveEntrance(const FString& Id, const FString* SourceBuildingId)
{
	const FInteriorEntrance* Found = FindEntranceById(Id, SourceBuildingId);
	if (!Found || !Generator)
	{
		return false;
	}
	if (Found->bMirrored)
	{
		// The door belongs to the building next door; taking it from there takes it from both.
		const FString Source = Found->SourceBuildingId;
		TSharedPtr<FJsonObject> Removed;
		if (!Generator->RemoveStoredEntrance(Source, Id, &Removed))
		{
			return false;
		}
		RefreshMirroredEntrances();
		RecordHistorySnapshotInternal(Source, MoveTemp(Removed));
		return true;
	}
	Entrances.RemoveAll([&Id](const FInteriorEntrance& E) { return E.Id == Id; });
	RefreshMirroredEntrances();
	Generator->SetInteriorDataForBuilding(LoadedBuildingId, SerializeCurrentInterior());
	RecordHistorySnapshot();
	return true;
}

bool AInteriorGenerator::GenerateFloor(int32 Seed, FFloorGenerationResult& OutResult)
{
	OutResult = FFloorGenerationResult();

	APolyBuilding* Building = (!LoadedBuildingId.IsEmpty() && Generator) ? Generator->FindBuildingById(LoadedBuildingId) : nullptr;
	if (!Building)
	{
		OutResult.Error = TEXT("No building interior is currently loaded.");
		return false;
	}
	if (!FloorInfoByLevel.Contains(ActiveFloor))
	{
		OutResult.Error = TEXT("The active floor doesn't exist.");
		return false;
	}
	const FInteriorRoomList* Existing = RoomsByFloor.Find(ActiveFloor);
	if (Existing && !Existing->Rooms.IsEmpty())
	{
		OutResult.Error = TEXT("This floor already has rooms or walls. Delete them first to generate it.");
		return false;
	}
	const float Scale = Generator->GetScale();
	if (Scale <= KINDA_SMALL_NUMBER)
	{
		OutResult.Error = TEXT("The project's scale is not valid.");
		return false;
	}

	// What the layout needs to know: the outline, this floor's doors in the outer wall, and the lifts and stairs that stand already.
	FFloorLayoutParams Params;
	Params.Seed = Seed;
	Params.UnitsPerMetre = 100.0 / Scale;
	Params.Outline = Building->GetFootprint();
	for (const FInteriorEntrance& Entrance : AllEntrances)
	{
		if (Entrance.Level == ActiveFloor && Params.Outline.IsValidIndex(Entrance.EdgeIndex))
		{
			FFloorDoor Door;
			Door.EdgeIndex = Entrance.EdgeIndex;
			Door.MiddleAlong = (Entrance.Offset + Entrance.Width * 0.5) / Scale;
			Door.Width = Entrance.Width / Scale;
			Params.Doors.Add(Door);
		}
	}
	TSet<FString> ExistingGroups;
	for (const FInteriorNavNode& Node : NavNodes)
	{
		TArray<FVector2D> Corners;
		GetConnectorFootprintCorners(Node.Type, Node.RotationDegrees, Node.SizeScale, Corners);
		if (Corners.Num() == 4)
		{
			for (FVector2D& Corner : Corners)
			{
				Corner = Node.Position + Corner / Scale;
			}
			Params.ConnectorFootprints.Add(Corners);
			Params.ConnectorCentres.Add(Node.Position);
			if (!Node.ConnectorGroupId.IsEmpty())
			{
				ExistingGroups.Add(Node.ConnectorGroupId);
			}
		}
	}
	Params.bMakeCore = ExistingGroups.IsEmpty();

	FFloorLayout Layout;
	if (!FloorLayout::Generate(Params, Layout, OutResult.Error))
	{
		return false;
	}

	const int32 Level = ActiveFloor;
	const TArray<int32> AllLevels = GetFloorLevels();

	bBulkEditing = true;
	// A new core: its lifts reach every floor and its stair the floors either side, as far as nothing blocks them on those floors.
	for (const FFloorConnector& Connector : Layout.Connectors)
	{
		TArray<int32> Floors;
		const bool bStair = Connector.Type != EInteriorNavNodeType::Elevator;
		for (const int32 Floor : AllLevels)
		{
			// A lift reaches every floor, a stair the floor itself and the one above and the one below.
			if (!bStair || FMath::Abs(LayoutValidation::LevelIndex(Floor) - LayoutValidation::LevelIndex(Level)) <= 1)
			{
				Floors.Add(Floor);
			}
		}
		// Asked quietly first, so a floor where something is in the way is a "just this floor", not a line in the error log.
		for (int32 Floor : Floors)
		{
			if (!CanPlaceConnectorOnFloor(Connector.Type, Connector.Position, Floor, Connector.RotationDegrees, 1.f, FString(), false))
			{
				Floors = { Level };
				break;
			}
		}
		const FString GroupId = PlaceConnectorNode(Connector.Type, Connector.Position, Floors);
		if (!GroupId.IsEmpty())
		{
			if (!FMath::IsNearlyZero(Connector.RotationDegrees))
			{
				RotateConnectorGroup(GroupId, Connector.RotationDegrees);
			}
			++OutResult.ConnectorsPlaced;
		}
	}

	// Lifts and stairs the building already had are used as they are, and made to reach this floor.
	for (const FString& GroupId : ExistingGroups)
	{
		TArray<int32> Floors;
		for (const FInteriorNavNode& Node : NavNodes)
		{
			if (Node.ConnectorGroupId == GroupId)
			{
				Floors = Node.ConnectsFloors;
				break;
			}
		}
		if (!Floors.Contains(Level))
		{
			const FInteriorNavNode* Sample = NavNodes.FindByPredicate([&GroupId](const FInteriorNavNode& Node) { return Node.ConnectorGroupId == GroupId; });
			if (!Sample || !CanPlaceConnectorOnFloor(Sample->Type, Sample->Position, Level, Sample->RotationDegrees, Sample->SizeScale, GroupId, false))
			{
				continue;
			}
			Floors.Add(Level);
			Floors.Sort();
			if (SetConnectorFloors(GroupId, Floors))
			{
				++OutResult.ConnectorsReused;
			}
		}
		else
		{
			++OutResult.ConnectorsReused;
		}
	}

	int32 RoomNumber = 0;
	for (const FFloorRoom& Proposed : Layout.Rooms)
	{
		// What the creation function would refuse is skipped quietly, so a failed room is not an error in the log.
		if (!IsFootprintFullyInsidePolygon(Proposed.Footprint, Building->GetFootprint()) || DoesFootprintBlockConnector(Proposed.Footprint, true, Level))
		{
			++OutResult.RoomsSkipped;
			continue;
		}
		FString CreateError;
		const FString Name = FString::Printf(TEXT("%s %s-%02d"), *Proposed.Type, *LayoutValidation::LevelLabel(Level), ++RoomNumber);
		AInteriorRoom* Room = CreateRoomFromFootprintWithTags(Proposed.Footprint, FString(), Name, true, false, false, CreateError, { TEXT("generated") }, Proposed.Type);
		if (!Room)
		{
			++OutResult.RoomsSkipped;
			continue;
		}
		++OutResult.RoomsCreated;

		// The door onto the corridor, in the middle of the side that faces it.
		constexpr float DoorWidth = 90.f;
		const int32 Count = Proposed.Footprint.Num();
		const float EdgeLength = static_cast<float>(FVector2D::Distance(Proposed.Footprint[Proposed.DoorEdgeIndex], Proposed.Footprint[(Proposed.DoorEdgeIndex + 1) % Count])) * Scale;
		if (EdgeLength >= DoorWidth + 20.f)
		{
			const float Offset = FMath::Clamp(EdgeLength * Proposed.DoorFraction - DoorWidth * 0.5f, 0.f, EdgeLength - DoorWidth);
			if (!AddDoorToRoom(Room->RoomId, Proposed.DoorEdgeIndex, Offset).IsEmpty())
			{
				++OutResult.DoorsCreated;
			}
		}
	}

	bBulkEditing = false;
	RecordHistorySnapshot();
	return true;
}

void AInteriorGenerator::SetRoomColoursVisible(bool bVisible)
{
	bRoomColoursVisible = bVisible;
	for (TPair<int32, FInteriorRoomList>& Pair : RoomsByFloor)
	{
		for (AInteriorRoom* Room : Pair.Value.Rooms)
		{
			if (Room)
			{
				Room->SetTypeColourShown(bVisible);
			}
		}
	}
}

bool AInteriorGenerator::SetRoomType(const FString& RoomId, const FString& NewType)
{
	AInteriorRoom* Room = GetRoomById(RoomId);
	if (!Room || !Room->IsClosedLoop()) return false;
	const FString Normalized = RoomTypes::Normalize(NewType);
	if (Room->RoomType != Normalized)
	{
		Room->RoomType = Normalized;
		Room->RefreshFloorTint();
		RecordHistorySnapshot();
	}
	return true;
}

bool AInteriorGenerator::SetRoomTransitPolicy(const FString& RoomId, ERoomTransitPolicy Policy)
{
	AInteriorRoom* Room = GetRoomById(RoomId);
	if (!Room || !Room->IsClosedLoop() || static_cast<uint8>(Policy) > static_cast<uint8>(ERoomTransitPolicy::EndpointOnly)) return false;
	if (Room->TransitPolicy != Policy) { Room->TransitPolicy = Policy; RecordHistorySnapshot(); }
	return true;
}

ERoomTransitPolicy AInteriorGenerator::GetRoomTransitPolicy(const FString& RoomId) const
{
	const AInteriorRoom* Room = GetRoomById(RoomId);
	return Room ? Room->TransitPolicy : ERoomTransitPolicy::Automatic;
}

FString AInteriorGenerator::GetRoomType(const FString& RoomId) const
{
	const AInteriorRoom* Room = GetRoomById(RoomId);
	return Room ? Room->RoomType : RoomTypes::Default();
}

FString AInteriorGenerator::GetRoomName(const FString& RoomId) const
{
	for (const auto& Pair : RoomsByFloor)
	{
		for (const AInteriorRoom* Room : Pair.Value.Rooms)
		{
			if (Room && Room->RoomId == RoomId)
			{
				return Room->RoomName;
			}
		}
	}

	return FString();
}

bool AInteriorGenerator::IsRoomClosedLoop(const FString& RoomId) const
{
	for (const auto& Pair : RoomsByFloor)
	{
		for (const AInteriorRoom* Room : Pair.Value.Rooms)
		{
			if (Room && Room->RoomId == RoomId)
			{
				return Room->IsClosedLoop();
			}
		}
	}

	return false;
}

TSharedRef<FJsonObject> AInteriorGenerator::SerializeCurrentInterior() const
{
	TSharedRef<FJsonObject> InteriorObject = MakeShared<FJsonObject>();

	TArray<int32> Levels;
	FloorInfoByLevel.GetKeys(Levels);
	Levels.Sort();

	TArray<TSharedPtr<FJsonValue>> FloorsArray;
	for (int32 Level : Levels)
	{
		const FInteriorFloorInfo& FloorInfo = FloorInfoByLevel[Level];

		TSharedRef<FJsonObject> FloorObject = MakeShared<FJsonObject>();
		FloorObject->SetNumberField(TEXT("level"), Level);
		FloorObject->SetNumberField(TEXT("wallHeight"), FloorInfo.WallHeight);
		FloorObject->SetNumberField(TEXT("wallThickness"), FloorInfo.WallThickness);
		// Written only when there is something to say, so older files and plain floors read as before.
		if (!FloorInfo.Name.IsEmpty()) FloorObject->SetStringField(TEXT("name"), FloorInfo.Name);
		if (FloorInfo.bOpen) FloorObject->SetBoolField(TEXT("open"), true);

		TArray<TSharedPtr<FJsonValue>> RoomsArray;
		if (const FInteriorRoomList* RoomList = RoomsByFloor.Find(Level))
		{
			for (const AInteriorRoom* Room : RoomList->Rooms)
			{
				if (!Room)
				{
					continue;
				}

				TSharedRef<FJsonObject> RoomObject = MakeShared<FJsonObject>();
				RoomObject->SetStringField(TEXT("id"), Room->RoomId);
				if (!Room->NavigationId.IsEmpty()) RoomObject->SetStringField(TEXT("navigationId"), Room->NavigationId);
				RoomObject->SetStringField(TEXT("name"), Room->RoomName);
				TArray<TSharedPtr<FJsonValue>> SerializedTags;
				for (const FString& Tag : Room->RoomTags) SerializedTags.Add(MakeShared<FJsonValueString>(Tag));
				RoomObject->SetArrayField(TEXT("tags"), SerializedTags);
				if (Room->RoomType != RoomTypes::Default())
				{
					RoomObject->SetStringField(TEXT("roomType"), Room->RoomType);
				}
				RoomObject->SetStringField(TEXT("access"), Room->bIsPublic ? TEXT("public") : TEXT("private"));
				RoomObject->SetBoolField(TEXT("requireKey"), Room->bRequiresKey);
				if (Room->TransitPolicy != ERoomTransitPolicy::Automatic)
					RoomObject->SetBoolField(TEXT("allowTransit"), Room->TransitPolicy == ERoomTransitPolicy::Allow);
				RoomObject->SetBoolField(TEXT("closed"), Room->IsClosedLoop());

				TArray<TSharedPtr<FJsonValue>> FootprintArray;
				for (const FVector2D& Point : Room->GetFootprint())
				{
					TArray<TSharedPtr<FJsonValue>> PointArray;
					PointArray.Add(MakeShared<FJsonValueNumber>(Point.X));
					PointArray.Add(MakeShared<FJsonValueNumber>(Point.Y));
					FootprintArray.Add(MakeShared<FJsonValueArray>(PointArray));
				}
				RoomObject->SetArrayField(TEXT("footprint"), FootprintArray);

				TArray<TSharedPtr<FJsonValue>> OpeningsArray;
				for (const FInteriorOpening& Opening : Room->GetOpenings())
				{
					TSharedRef<FJsonObject> OpeningObject = MakeShared<FJsonObject>();
					OpeningObject->SetStringField(TEXT("id"), Opening.Id);
					OpeningObject->SetStringField(TEXT("type"), OpeningTypeToString(Opening.Type));
					OpeningObject->SetNumberField(TEXT("edgeIndex"), Opening.EdgeIndex);
					OpeningObject->SetNumberField(TEXT("offset"), Opening.Offset);
					OpeningObject->SetNumberField(TEXT("width"), Opening.Width);
					if (Opening.Type == EInteriorOpeningType::Window)
					{
						OpeningObject->SetNumberField(TEXT("height"), Opening.Height);
						OpeningObject->SetNumberField(TEXT("sillHeight"), Opening.SillHeight);
					}
					if (Opening.Type == EInteriorOpeningType::Door)
					{
						if (!Opening.InputId.IsEmpty())
						{
							OpeningObject->SetStringField(TEXT("inputId"), Opening.InputId);
						}
						if (!Opening.ConnectsTo.IsEmpty())
						{
							OpeningObject->SetStringField(TEXT("connectsTo"), Opening.ConnectsTo);
						}
					}
					OpeningsArray.Add(MakeShared<FJsonValueObject>(OpeningObject));
				}
				RoomObject->SetArrayField(TEXT("openings"), OpeningsArray);

				RoomsArray.Add(MakeShared<FJsonValueObject>(RoomObject));
			}
		}
		FloorObject->SetArrayField(TEXT("rooms"), RoomsArray);

		TArray<TSharedPtr<FJsonValue>> NavNodesArray;
		for (const FInteriorNavNode& Node : NavNodes)
		{
			if (Node.Level != Level)
			{
				continue;
			}

			TSharedRef<FJsonObject> NodeObject = MakeShared<FJsonObject>();
			NodeObject->SetStringField(TEXT("id"), Node.Id);
			NodeObject->SetStringField(TEXT("type"), NavNodeTypeToString(Node.Type));

			TArray<TSharedPtr<FJsonValue>> PositionArray;
			PositionArray.Add(MakeShared<FJsonValueNumber>(Node.Position.X));
			PositionArray.Add(MakeShared<FJsonValueNumber>(Node.Position.Y));
			NodeObject->SetArrayField(TEXT("position"), PositionArray);

			if (Node.ConnectsFloors.Num() > 0)
			{
				TArray<TSharedPtr<FJsonValue>> ConnectsFloorsArray;
				for (int32 ConnectedLevel : Node.ConnectsFloors)
				{
					ConnectsFloorsArray.Add(MakeShared<FJsonValueNumber>(ConnectedLevel));
				}
				NodeObject->SetArrayField(TEXT("connectsFloors"), ConnectsFloorsArray);
			}

			if (!Node.ConnectorGroupId.IsEmpty())
			{
				NodeObject->SetStringField(TEXT("connectorGroupId"), Node.ConnectorGroupId);
			}

			// Omitted when still at their defaults (0/1), same "only write it if it's not the no-op
			// value" convention as ConnectsFloors/ConnectorGroupId above - a PathNode (or a connector
			// nobody's rotated/scaled yet) round-trips without picking up clutter.
			if (!FMath::IsNearlyZero(Node.RotationDegrees))
			{
				NodeObject->SetNumberField(TEXT("rotationDegrees"), Node.RotationDegrees);
			}
			if (!FMath::IsNearlyEqual(Node.SizeScale, 1.f))
			{
				NodeObject->SetNumberField(TEXT("sizeScale"), Node.SizeScale);
			}

			NavNodesArray.Add(MakeShared<FJsonValueObject>(NodeObject));
		}
		FloorObject->SetArrayField(TEXT("navNodes"), NavNodesArray);

		// Written only when the floor has some, so older files read as before.
		TArray<TSharedPtr<FJsonValue>> UtilitiesArray;
		for (const FInteriorUtility& Utility : Utilities)
		{
			if (Utility.Level != Level) continue;
			TSharedRef<FJsonObject> UtilityObject = MakeShared<FJsonObject>();
			UtilityObject->SetStringField(TEXT("id"), Utility.Id);
			UtilityObject->SetStringField(TEXT("type"), Utility.Type);
			if (!Utility.Name.IsEmpty()) UtilityObject->SetStringField(TEXT("name"), Utility.Name);
			UtilityObject->SetArrayField(TEXT("position"), { MakeShared<FJsonValueNumber>(Utility.Position.X), MakeShared<FJsonValueNumber>(Utility.Position.Y) });
			UtilitiesArray.Add(MakeShared<FJsonValueObject>(UtilityObject));
		}
		if (!UtilitiesArray.IsEmpty()) FloorObject->SetArrayField(TEXT("utilities"), UtilitiesArray);

		if (const FInteriorReferenceImage* Image = ReferenceImages.Find(Level))
		{
			TSharedRef<FJsonObject> ImageObject = MakeShared<FJsonObject>();
			ImageObject->SetStringField(TEXT("path"), Image->Path);
			ImageObject->SetArrayField(TEXT("center"), { MakeShared<FJsonValueNumber>(Image->Center.X), MakeShared<FJsonValueNumber>(Image->Center.Y) });
			ImageObject->SetNumberField(TEXT("width"), Image->Width);
			ImageObject->SetNumberField(TEXT("opacity"), Image->Opacity);
			if (!Image->bVisible) ImageObject->SetBoolField(TEXT("visible"), false);
			if (Image->HasCrop())
			{
				ImageObject->SetArrayField(TEXT("crop"), { MakeShared<FJsonValueNumber>(Image->CropLeft), MakeShared<FJsonValueNumber>(Image->CropTop),
					MakeShared<FJsonValueNumber>(Image->CropRight), MakeShared<FJsonValueNumber>(Image->CropBottom) });
			}
			FloorObject->SetObjectField(TEXT("referenceImage"), ImageObject);
		}

		FloorsArray.Add(MakeShared<FJsonValueObject>(FloorObject));
	}

	InteriorObject->SetArrayField(TEXT("floors"), FloorsArray);

	if (!Entrances.IsEmpty())
	{
		TArray<TSharedPtr<FJsonValue>> EntranceArray;
		for (const FInteriorEntrance& Entrance : Entrances)
		{
			EntranceArray.Add(MakeShared<FJsonValueObject>(InteriorEntrances::ToJson(Entrance)));
		}
		InteriorObject->SetArrayField(TEXT("entrances"), EntranceArray);
	}
	return InteriorObject;
}

const TArray<AInteriorRoom*>& AInteriorGenerator::GetRoomsOnFloor(int32 Level) const
{
	static const TArray<AInteriorRoom*> Empty;
	const FInteriorRoomList* List = RoomsByFloor.Find(Level);
	return List ? List->Rooms : Empty;
}
AInteriorRoom* AInteriorGenerator::GetRoomById(const FString& RoomId) const
{
	for (const auto& FloorPair : RoomsByFloor)
	{
		for (AInteriorRoom* Room : FloorPair.Value.Rooms)
		{
			if (Room && Room->RoomId == RoomId)
			{
				return Room;
			}
		}
	}

	return nullptr;
}
TSharedPtr<FJsonObject> AInteriorGenerator::CreateTranslatedInteriorCopy(
	const TSharedPtr<FJsonObject>& SourceInterior,
	const FVector2D& MoveOffset
) const
{
	if (!SourceInterior.IsValid())
	{
		return nullptr;
	}

	// Deep-copy the JSON first so the pasted building does not
	// share its interior JSON with the original building.
	FString JsonString;

	TSharedRef<TJsonWriter<>> Writer =
		TJsonWriterFactory<>::Create(&JsonString);

	if (!FJsonSerializer::Serialize(SourceInterior.ToSharedRef(), Writer))
	{
		return nullptr;
	}

	TSharedPtr<FJsonObject> NewInterior;

	TSharedRef<TJsonReader<>> Reader =
		TJsonReaderFactory<>::Create(JsonString);

	if (!FJsonSerializer::Deserialize(Reader, NewInterior) ||
		!NewInterior.IsValid())
	{
		return nullptr;
	}

	// Link doors belong to the original site. A paste can be anywhere and must not alter its old neighbours.
	const TArray<TSharedPtr<FJsonValue>>* EntranceValues = nullptr;
	if (NewInterior->TryGetArrayField(TEXT("entrances"), EntranceValues))
	{
		auto OwnedDoors = *EntranceValues;
		OwnedDoors.RemoveAll([](const TSharedPtr<FJsonValue>& Value)
		{
			const TSharedPtr<FJsonObject>* Door = nullptr;
			FString Kind;
			return Value && Value->TryGetObject(Door) && Door->IsValid()
				&& (*Door)->TryGetStringField(TEXT("kind"), Kind) && Kind.Equals(TEXT("link"), ESearchCase::IgnoreCase);
		});
		NewInterior->SetArrayField(TEXT("entrances"), MoveTemp(OwnedDoors));
	}

	// Get all floors.
	const TArray<TSharedPtr<FJsonValue>>* FloorsArray = nullptr;

	if (!NewInterior->TryGetArrayField(TEXT("floors"), FloorsArray))
	{
		return NewInterior;
	}

	for (const TSharedPtr<FJsonValue>& FloorValue : *FloorsArray)
	{
		TSharedPtr<FJsonObject> FloorObject = FloorValue->AsObject();

		if (!FloorObject.IsValid())
		{
			continue;
		}

		// -------------------------
		// Move rooms / walls
		// -------------------------
		const TArray<TSharedPtr<FJsonValue>>* RoomsArray = nullptr;

		if (FloorObject->TryGetArrayField(TEXT("rooms"), RoomsArray))
		{
			for (const TSharedPtr<FJsonValue>& RoomValue : *RoomsArray)
			{
				TSharedPtr<FJsonObject> RoomObject = RoomValue->AsObject();

				if (!RoomObject.IsValid())
				{
					continue;
				}

				const TArray<TSharedPtr<FJsonValue>>* FootprintArray = nullptr;

				if (!RoomObject->TryGetArrayField(
					TEXT("footprint"),
					FootprintArray))
				{
					continue;
				}

				TArray<TSharedPtr<FJsonValue>> NewFootprint;

				for (const TSharedPtr<FJsonValue>& PointValue : *FootprintArray)
				{
					const TArray<TSharedPtr<FJsonValue>>* Pair = nullptr;

					if (PointValue->TryGetArray(Pair) && Pair->Num() >= 2)
					{
						TArray<TSharedPtr<FJsonValue>> NewPair;

						NewPair.Add(
							MakeShared<FJsonValueNumber>(
								(*Pair)[0]->AsNumber() + MoveOffset.X));

						NewPair.Add(
							MakeShared<FJsonValueNumber>(
								(*Pair)[1]->AsNumber() + MoveOffset.Y));

						NewFootprint.Add(
							MakeShared<FJsonValueArray>(NewPair));
					}
				}

				RoomObject->SetArrayField(
					TEXT("footprint"),
					NewFootprint);
			}
		}

		// -------------------------
		// Move the reference image
		// -------------------------
		const TSharedPtr<FJsonObject>* MovedImage = nullptr;
		const TArray<TSharedPtr<FJsonValue>>* MovedCenter = nullptr;
		if (FloorObject->TryGetObjectField(TEXT("referenceImage"), MovedImage) && MovedImage->IsValid()
			&& (*MovedImage)->TryGetArrayField(TEXT("center"), MovedCenter) && MovedCenter->Num() >= 2)
		{
			(*MovedImage)->SetArrayField(TEXT("center"), { MakeShared<FJsonValueNumber>((*MovedCenter)[0]->AsNumber() + MoveOffset.X),
				MakeShared<FJsonValueNumber>((*MovedCenter)[1]->AsNumber() + MoveOffset.Y) });
		}

		// -------------------------
		// Move utility points
		// -------------------------
		const TArray<TSharedPtr<FJsonValue>>* UtilityValues = nullptr;
		if (FloorObject->TryGetArrayField(TEXT("utilities"), UtilityValues))
		{
			for (const TSharedPtr<FJsonValue>& UtilityValue : *UtilityValues)
			{
				const TSharedPtr<FJsonObject> UtilityObject = UtilityValue.IsValid() ? UtilityValue->AsObject() : nullptr;
				const TArray<TSharedPtr<FJsonValue>>* UtilityPosition = nullptr;
				if (UtilityObject.IsValid() && UtilityObject->TryGetArrayField(TEXT("position"), UtilityPosition) && UtilityPosition->Num() >= 2)
				{
					UtilityObject->SetArrayField(TEXT("position"), { MakeShared<FJsonValueNumber>((*UtilityPosition)[0]->AsNumber() + MoveOffset.X),
						MakeShared<FJsonValueNumber>((*UtilityPosition)[1]->AsNumber() + MoveOffset.Y) });
				}
			}
		}

		// -------------------------
		// Move nav nodes/connectors
		// -------------------------
		const TArray<TSharedPtr<FJsonValue>>* NavNodesArray = nullptr;

		if (FloorObject->TryGetArrayField(TEXT("navNodes"), NavNodesArray))
		{
			for (const TSharedPtr<FJsonValue>& NodeValue : *NavNodesArray)
			{
				TSharedPtr<FJsonObject> NodeObject = NodeValue->AsObject();

				if (!NodeObject.IsValid())
				{
					continue;
				}

				const TArray<TSharedPtr<FJsonValue>>* PositionArray = nullptr;

				if (NodeObject->TryGetArrayField(
					TEXT("position"),
					PositionArray) &&
					PositionArray->Num() >= 2)
				{
					TArray<TSharedPtr<FJsonValue>> NewPosition;

					NewPosition.Add(
						MakeShared<FJsonValueNumber>(
							(*PositionArray)[0]->AsNumber() + MoveOffset.X));

					NewPosition.Add(
						MakeShared<FJsonValueNumber>(
							(*PositionArray)[1]->AsNumber() + MoveOffset.Y));

					NodeObject->SetArrayField(
						TEXT("position"),
						NewPosition);
				}
			}
		}
	}

	return NewInterior;
}
void AInteriorGenerator::SyncInteriorToBuildingGenerator()
{
	if (LoadedBuildingId.IsEmpty() || !Generator)
	{
		return;
	}

	Generator->SetInteriorDataForBuilding(LoadedBuildingId, SerializeCurrentInterior(), false);
}
void AInteriorGenerator::NotifyNavigationLayoutChanged()
{
	++RoomSearchRevision;
	if (!bLoadingInterior && !bBulkEditing && !bIsRestoringHistory)
	{
		++NavigationRevision;
		OnNavigationLayoutChanged.Broadcast();
	}
}

void AInteriorGenerator::RecordHistorySnapshot()
{
	RecordHistorySnapshotInternal(FString(), nullptr);
}

void AInteriorGenerator::RecordHistorySnapshotInternal(const FString& EntranceOwnerId, TSharedPtr<FJsonObject> RemovedEntrance)
{
	// Only a new snapshot is an edit: selecting a door can also finish a gesture and record
	// the same state. Live previews notify separately, before their eventual commit.
	if (bIsRestoringHistory || bBulkEditing || LoadedBuildingId.IsEmpty())
	{
		++RoomSearchRevision;
		return;
	}

	const APolyBuilding* Building = Generator ? Generator->FindBuildingById(LoadedBuildingId) : nullptr;
	if (!Building) return;

	// Convert the current live interior into JSON. The shell can have unauthored floors.
	TSharedRef<FJsonObject> InteriorObject = SerializeCurrentInterior();
	FInteriorHistorySnapshot Snapshot;
	Snapshot.FloorCount = Building->GetFloorCount();
	Snapshot.FirstLevel = Building->GetFirstLevel();
	Snapshot.EntranceOwnerId = EntranceOwnerId;
	Snapshot.RemovedEntrance = MoveTemp(RemovedEntrance);
	Snapshot.bReferenceImagesOnly = bRecordingReferenceImageEdit;
	FString Json;
	TSharedRef<TJsonWriter<>> Writer = TJsonWriterFactory<>::Create(&Json);

	if (!FJsonSerializer::Serialize(InteriorObject, Writer))
	{
		UE_LOG(LogTemp, Error,
			TEXT("RecordHistorySnapshot: failed to serialize interior"));
		return;
	}

	// Don't store the exact same state twice.
	if (!Snapshot.RemovedEntrance && HistoryIndex >= 0 &&
		InteriorHistory.IsValidIndex(HistoryIndex) &&
		InteriorHistory[HistoryIndex].FloorCount == Snapshot.FloorCount &&
		InteriorHistory[HistoryIndex].Json.Equals(Json))
	{
		return;
	}

	// If we Undo and then make a new edit, the old Redo path
	// must be discarded.
	if (HistoryIndex < InteriorHistory.Num() - 1)
	{
		InteriorHistory.RemoveAt(
			HistoryIndex + 1,
			InteriorHistory.Num() - HistoryIndex - 1);
	}

	Snapshot.Json.Set(MoveTemp(Json));
	InteriorHistory.Add(MoveTemp(Snapshot));
	HistoryIndex = InteriorHistory.Num() - 1;
	NotifyNavigationLayoutChanged();

	UE_LOG(LogTemp, Log,
		TEXT("History snapshot recorded. Index=%d Total=%d"),
		HistoryIndex,
		InteriorHistory.Num());
}


bool AInteriorGenerator::Undo()
{
	return RestoreHistorySnapshot(HistoryIndex - 1);
}


bool AInteriorGenerator::Redo()
{
	return RestoreHistorySnapshot(HistoryIndex + 1);
}

bool AInteriorGenerator::RestoreHistorySnapshot(int32 TargetIndex)
{
	if (!InteriorHistory.IsValidIndex(HistoryIndex) || !InteriorHistory.IsValidIndex(TargetIndex)) return false;

	APolyBuilding* Building = Generator ? Generator->FindBuildingById(LoadedBuildingId) : nullptr;
	if (!Building)
	{
		UE_LOG(LogTemp, Warning,
			TEXT("History: no interior is currently loaded"));
		return false;
	}

	const FString BuildingId = LoadedBuildingId;
	const int32 PreviousActiveFloor = ActiveFloor;

	const FInteriorHistorySnapshot& Snapshot = InteriorHistory[TargetIndex];

	FString Json;
	if (!Snapshot.Json.Read(Json))
	{
		UE_LOG(LogTemp, Error, TEXT("History: could not decompress snapshot"));
		return false;
	}
	TSharedPtr<FJsonObject> RestoredInterior;
	TSharedRef<TJsonReader<>> Reader =
		TJsonReaderFactory<>::Create(Json);

	if (!FJsonSerializer::Deserialize(Reader, RestoredInterior) ||
		!RestoredInterior.IsValid())
	{
		UE_LOG(LogTemp, Error,
			TEXT("History: failed to deserialize history snapshot"));
		return false;
	}

	const bool bUndo = TargetIndex < HistoryIndex;
	const FInteriorHistorySnapshot& Edit = bUndo ? InteriorHistory[HistoryIndex] : Snapshot;
	// A step that only changed the pictures: put the pictures of that snapshot back and leave the rooms alone.
	if (FMath::Abs(TargetIndex - HistoryIndex) == 1 && Edit.bReferenceImagesOnly && !Edit.RemovedEntrance)
	{
		TMap<int32, FInteriorReferenceImage> Pictures;
		const TArray<TSharedPtr<FJsonValue>>* Floors = nullptr;
		if (RestoredInterior->TryGetArrayField(TEXT("floors"), Floors))
		{
			for (const TSharedPtr<FJsonValue>& Value : *Floors)
			{
				const TSharedPtr<FJsonObject> FloorObject = Value.IsValid() ? Value->AsObject() : nullptr;
				FInteriorReferenceImage Picture;
				int32 FloorLevel = 1;
				if (FloorObject.IsValid() && FloorObject->TryGetNumberField(TEXT("level"), FloorLevel) && ReadReferenceImageOfFloor(*FloorObject, Picture))
				{
					Pictures.Add(FloorLevel, Picture);
				}
			}
		}
		ReferenceImages = MoveTemp(Pictures);
		HistoryIndex = TargetIndex;
		return true;
	}
	const auto ApplyEntranceEdit = [&](bool bRestore)
	{
		if (!Edit.RemovedEntrance) return true;
		return bRestore
			? Generator->RestoreStoredEntrance(Edit.EntranceOwnerId, Edit.RemovedEntrance)
			: Generator->RemoveStoredEntrance(Edit.EntranceOwnerId, Edit.RemovedEntrance->GetStringField(TEXT("id")));
	};
	TGuardValue<bool> Restoring(bIsRestoringHistory, true);
	if (!ApplyEntranceEdit(bUndo)) return false;

	if (Building->GetFloorCount() != Snapshot.FloorCount || Building->GetFirstLevel() != Snapshot.FirstLevel)
	{
		Building->SetLevelRange(Snapshot.FirstLevel, LayoutValidation::LevelAfter(Snapshot.FirstLevel, Snapshot.FloorCount - 1));
	}

	Generator->SetInteriorDataForBuilding(
		BuildingId,
		RestoredInterior);

	const int32 LoadResult =
		LoadInteriorForBuilding(BuildingId);

	if (LoadResult < 0)
	{
		ApplyEntranceEdit(!bUndo);

		UE_LOG(LogTemp, Error,
			TEXT("History: failed to restore interior"));
		return false;
	}

	HistoryIndex = TargetIndex;

	if (FloorInfoByLevel.Contains(PreviousActiveFloor))
	{
		SetActiveFloor(PreviousActiveFloor);
	}

	NotifyNavigationLayoutChanged();

	UE_LOG(LogTemp, Log,
		TEXT("History restored. Index=%d"),
		HistoryIndex);

	return true;
}


void AInteriorGenerator::ClearHistory()
{
	InteriorHistory.Empty();
	HistoryIndex = -1;
	bIsRestoringHistory = false;

	UE_LOG(LogTemp, Log,
		TEXT("Undo/Redo history cleared"));
}
