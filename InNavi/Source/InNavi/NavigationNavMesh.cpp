#include "NavigationNavMesh.h"
#include "CompGeom/Delaunay2.h"
#include "Curve/PolygonIntersectionUtils.h"
#include "Curve/PolygonOffsetUtils.h"
#include "Detour/DetourNavMesh.h"
#include "Detour/DetourNavMeshBuilder.h"
#include "Detour/DetourNavMeshQuery.h"

namespace InNaviNavMesh
{
	using namespace UE::Geometry;
	FGeneralPolygon2d Polygon(const TArray<FVector2D>& Points)
	{
		FPolygon2d Outer(Points);
		if (Outer.IsClockwise()) Outer.Reverse();
		return FGeneralPolygon2d(Outer);
	}
}

TSharedPtr<FNavigationNavMesh> FNavigationNavMesh::Build(const TArray<FVector2D>& Boundary,
	const TArray<FWall>& Walls, const TArray<TArray<FVector2D>>& Exclusions, double Clearance, bool bSolidBoundary)
{
	using namespace InNaviNavMesh;
	if (Boundary.Num() < 3) return nullptr;
	FBox2D Bounds(Boundary);
	auto FailedBuild = [&](const TCHAR* Reason) -> TSharedPtr<FNavigationNavMesh>
	{
		UE_LOG(LogTemp, Verbose, TEXT("[NavMesh] build failed (%s), boundary minimum %s"), Reason, *Bounds.Min.ToString());
		return nullptr;
	};
	// Detour's tile vertices use 16-bit coordinates. The guard also covers quantization of a
	// triangulated obstacle, so rounding cannot move a route inside the requested clearance.
	const double Cell = FMath::Max(0.001, Bounds.GetSize().GetMax() / 60000.0);
	const double Guard = Cell * 3;
	TArray<FGeneralPolygon2d> Walkable { Polygon(Boundary) };
	// A room-local boundary clips semantic ownership, not a continuous wall: its authored
	// wall segments already supply clearance and its open door mouths must stay reachable.
	const double BoundaryInset = (bSolidBoundary ? Clearance : 0.0) + Guard;
	if (Clearance > 0 && !PolygonsOffset(-BoundaryInset, Walkable, Walkable, false, 2.0, EPolygonOffsetJoinType::Miter)) return FailedBuild(TEXT("boundary offset"));
	TArray<FGeneralPolygon2d> Obstacles;
	for (const FWall& Wall : Walls)
	{
		// Circumscribed end caps conservatively retain clearance around the ends of open walls.
		constexpr int32 Sides = 16;
		const double Radius = (Clearance + Guard) / FMath::Cos(PI / Sides);
		const FVector2D Dir = (Wall.B - Wall.A).GetSafeNormal();
		const double Angle = FMath::Atan2(Dir.Y, Dir.X);
		TArray<FVector2D> Capsule;
		for (int32 I = 0; I <= Sides / 2; ++I)
		{
			const double A = Angle - PI / 2 + I * (2 * PI / Sides);
			Capsule.Add(Wall.B + FVector2D(FMath::Cos(A), FMath::Sin(A)) * Radius);
		}
		for (int32 I = 0; I <= Sides / 2; ++I)
		{
			const double A = Angle + PI / 2 + I * (2 * PI / Sides);
			Capsule.Add(Wall.A + FVector2D(FMath::Cos(A), FMath::Sin(A)) * Radius);
		}
		Obstacles.Add(Polygon(Capsule));
	}
	for (const auto& Exclusion : Exclusions) if (Exclusion.Num() >= 3)
	{
		TArray<FGeneralPolygon2d> Expanded;
		const TArray<FGeneralPolygon2d> Input { Polygon(Exclusion) };
		if (!PolygonsOffset(Guard, Input, Expanded, false, 2.0, EPolygonOffsetJoinType::Miter)) return FailedBuild(TEXT("exclusion offset"));
		Obstacles.Append(Expanded);
	}
	if (!Obstacles.IsEmpty() && !PolygonsDifference(Walkable, Obstacles, Walkable)) return FailedBuild(TEXT("difference"));
	if (Walkable.IsEmpty()) return Empty();
	TArray<unsigned short> Verts, Polys, Flags;
	TArray<unsigned char> Areas;
	TMap<FIntPoint, int32> Welded;
	TArray<FIndex3i> AllTriangles;
	for (const FGeneralPolygon2d& Region : Walkable)
	{
		FDelaunay2 Triangulator;
		// Clipped wall capsules can meet at a repeated boundary vertex. Preserve the
		// constrained edges by mapping duplicates to the triangulator's retained vertex.
		Triangulator.bAutomaticallyFixEdgesToDuplicateVertices = true;
		TArray<FIndex3i> Triangles;
		TArray<FVector2d> Points;
		if (!Triangulator.Triangulate(Region, &Triangles, &Points))
		{
			// Boolean clipping can leave sub-cell vertex clusters. Clean only within a
			// tenth of one cell; the three-cell guard still covers this and quantization.
			FGeneralPolygon2d Clean = Region; Clean.Simplify(Cell * 0.1, Cell * 0.1);
			FDelaunay2 Retry; Retry.bAutomaticallyFixEdgesToDuplicateVertices = true;
			if (!Retry.Triangulate(Clean, &Triangles, &Points)) return FailedBuild(TEXT("triangulate"));
		}
		TArray<int32> Indices;
		for (const FVector2d& P : Points)
		{
			const FIntPoint Q(FMath::RoundToInt((P.X - Bounds.Min.X) / Cell), FMath::RoundToInt((P.Y - Bounds.Min.Y) / Cell));
			int32* Existing = Welded.Find(Q);
			if (Existing) Indices.Add(*Existing);
			else
			{
				const int32 Index = Welded.Num();
				if (Index >= 65534) return FailedBuild(TEXT("vertex limit"));
				Welded.Add(Q, Index); Indices.Add(Index);
				Verts.Add(static_cast<unsigned short>(Q.X)); Verts.Add(0); Verts.Add(static_cast<unsigned short>(Q.Y));
			}
		}
		for (FIndex3i T : Triangles)
		{
			if (FVector2D::CrossProduct(Points[T.B] - Points[T.A], Points[T.C] - Points[T.A]) > 0) Swap(T.B, T.C);
			T = FIndex3i(Indices[T.A], Indices[T.B], Indices[T.C]);
			if (T.A != T.B && T.B != T.C && T.C != T.A) AllTriangles.Add(T);
		}
	}
	if (AllTriangles.IsEmpty() || AllTriangles.Num() >= 65534) return FailedBuild(TEXT("triangle count"));
	Polys.Init(0xffff, AllTriangles.Num() * 6);
	Flags.Init(1, AllTriangles.Num()); Areas.Init(0, AllTriangles.Num());
	TMap<uint64, FIntPoint> Edges;
	for (int32 I = 0; I < AllTriangles.Num(); ++I)
	{
		const FIndex3i& T = AllTriangles[I];
		for (int32 E = 0; E < 3; ++E)
		{
			const int32 A = T[E], B = T[(E + 1) % 3];
			Polys[I * 6 + E] = static_cast<unsigned short>(A);
			const uint64 Key = (static_cast<uint64>(FMath::Min(A, B)) << 32) | static_cast<uint32>(FMath::Max(A, B));
			if (const FIntPoint* Other = Edges.Find(Key))
			{
				Polys[I * 6 + 3 + E] = static_cast<unsigned short>(Other->X);
				Polys[Other->X * 6 + 3 + Other->Y] = static_cast<unsigned short>(I);
			}
			else Edges.Add(Key, FIntPoint(I, E));
		}
	}
	dtNavMeshCreateParams Params{};
	Params.verts = Verts.GetData(); Params.vertCount = Verts.Num() / 3;
	Params.polys = Polys.GetData(); Params.polyCount = AllTriangles.Num(); Params.nvp = 3;
	Params.polyFlags = Flags.GetData(); Params.polyAreas = Areas.GetData();
	Params.bmin[0] = Bounds.Min.X; Params.bmin[1] = 0; Params.bmin[2] = Bounds.Min.Y;
	Params.bmax[0] = Bounds.Max.X; Params.bmax[1] = 1; Params.bmax[2] = Bounds.Max.Y;
	Params.cs = Cell; Params.ch = 1; Params.walkableHeight = 1; Params.walkableRadius = Clearance;
	Params.buildBvTree = true;
	unsigned char* Bytes = nullptr; int Size = 0;
	if (!dtCreateNavMeshData(&Params, &Bytes, &Size)) return FailedBuild(TEXT("Detour build"));
	TArray<uint8> Data; Data.Append(Bytes, Size); dtFree(Bytes, DT_ALLOC_PERM_TILE_DATA);
	auto Result = Load(MoveTemp(Data));
	return Result ? Result : FailedBuild(TEXT("Detour load"));
}

TSharedPtr<FNavigationNavMesh> FNavigationNavMesh::Empty()
{
	return TSharedPtr<FNavigationNavMesh>(new FNavigationNavMesh());
}

TSharedPtr<FNavigationNavMesh> FNavigationNavMesh::Load(TArray<uint8> Bytes)
{
	if (Bytes.Num() < sizeof(dtMeshHeader)) return nullptr;
	TSharedPtr<FNavigationNavMesh> Result(new FNavigationNavMesh());
	Result->Data = MoveTemp(Bytes); Result->Mesh = dtAllocNavMesh();
	const auto* Header = reinterpret_cast<const dtMeshHeader*>(Result->Data.GetData());
	if (!Result->Mesh || Header->version != DT_NAVMESH_VERSION || Header->polyCount == 0) return nullptr;
	// UE 5.8 stores BV quantization in per-resolution navmesh parameters rather than in the
	// tile header. The upstream-style single-tile init overload does not initialize those.
	dtNavMeshParams Params{};
	for (int32 I = 0; I < 3; ++I) Params.orig[I] = Header->bmin[I];
	Params.tileWidth = Header->bmax[0] - Header->bmin[0]; Params.tileHeight = Header->bmax[2] - Header->bmin[2];
	if (Params.tileWidth <= 0 || Params.tileHeight <= 0) return nullptr;
	Params.maxTiles = 1; Params.maxPolys = Header->polyCount; Params.walkableHeight = 1;
	const double Cell = FMath::Max(0.001, FMath::Max(Params.tileWidth, Params.tileHeight) / 60000.0);
	for (auto& Resolution : Params.resolutionParams) Resolution.bvQuantFactor = 1.0 / Cell;
	if (dtStatusFailed(Result->Mesh->init(&Params))
		|| dtStatusFailed(Result->Mesh->addTile(Result->Data.GetData(), Result->Data.Num(), 0, 0, nullptr))) return nullptr;
	return Result;
}

FNavigationNavMesh::~FNavigationNavMesh() { dtFreeNavMesh(Mesh); }
int32 FNavigationNavMesh::GetPolygonCount() const { return Mesh ? static_cast<const dtNavMesh*>(Mesh)->getTile(0)->header->polyCount : 0; }

bool FNavigationNavMesh::FindPath(FVector2D Start, FVector2D End, double SnapDistance, TArray<FVector2D>& Out) const
{
	Out.Reset();
	if (!Mesh) return false;
	dtNavMeshQuery Query;
	if (dtStatusFailed(Query.init(Mesh, FMath::Clamp(GetPolygonCount() + 8, 64, 65535)))) return false;
	dtQueryFilter Filter;
	const dtReal A[] = { Start.X, 0, Start.Y }, B[] = { End.X, 0, End.Y };
	const dtReal Extents[] = { SnapDistance, 2, SnapDistance };
	dtReal PA[3], PB[3]; dtPolyRef RA = 0, RB = 0;
	const auto NearestA = Query.findNearestPoly(A, Extents, &Filter, &RA, PA);
	const auto NearestB = Query.findNearestPoly(B, Extents, &Filter, &RB, PB);
	if (dtStatusFailed(NearestA) || !RA || dtStatusFailed(NearestB) || !RB)
	{
		UE_LOG(LogTemp, Verbose, TEXT("[NavMesh] nearest failed: %u/%u refs %llu/%llu, %d polygons"), NearestA, NearestB, static_cast<uint64>(RA), static_cast<uint64>(RB), GetPolygonCount());
		return false;
	}
	dtQueryResult Corridor; dtReal Cost = 0;
	const dtStatus Status = Query.findPath(RA, RB, PA, PB, TNumericLimits<dtReal>::Max(), &Filter, Corridor, &Cost);
	// Detour reports partial corridors as successful too. They must never be advertised as arrivals.
	if (dtStatusFailed(Status) || dtStatusDetail(Status, DT_PARTIAL_RESULT | DT_OUT_OF_NODES)
		|| Corridor.size() == 0 || Corridor.getRef(Corridor.size() - 1) != RB)
	{
		UE_LOG(LogTemp, Verbose, TEXT("[NavMesh] corridor failed: %u, %d polygons, %llu to %llu"), Status, Corridor.size(), static_cast<uint64>(RA), static_cast<uint64>(RB));
		return false;
	}
	TArray<dtPolyRef> Refs; Refs.SetNum(Corridor.size()); Corridor.copyRefs(Refs.GetData(), Refs.Num());
	dtQueryResult Straight;
	if (dtStatusFailed(Query.findStraightPath(PA, PB, Refs.GetData(), Refs.Num(), Straight))) return false;
	Out.Add(Start);
	for (int32 I = 0; I < Straight.size(); ++I)
	{
		const dtReal* P = Straight.getPos(I);
		const FVector2D Point(P[0], P[2]);
		if (!Out.Last().Equals(Point, 0.00001)) Out.Add(Point);
	}
	if (!Out.Last().Equals(End, 0.00001)) Out.Add(End);
	else Out.Last() = End;
	return true;
}
