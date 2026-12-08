#pragma once

#include "CoreMinimal.h"
#include "InteriorTypes.h"

class AInteriorGenerator;
class APolyBuilding;
class ABuildingGenerator;
namespace LayoutValidation { struct FReport; }

enum class ENavigationRouteBackend : uint8 { Dijkstra, NavMesh };

struct FNavigationRouteMetrics
{
	ENavigationRouteBackend Backend = ENavigationRouteBackend::NavMesh;
	double PreparationMs = 0, SearchMs = 0;
	int64 GraphBytes = 0, MeshBytes = 0;
	int32 Vertices = 0, Edges = 0, Polygons = 0, SearchSteps = 0;
	bool bCacheHit = false;
};

// Positions are in the interior's unscaled footprint coordinates, not screen coordinates.
struct FNavigationRoutePoint
{
	FVector2D Position = FVector2D::ZeroVector;
	int32 Floor = 1;
	FString ConnectorId;
	EInteriorNavNodeType ConnectorType = EInteriorNavNodeType::PathNode;
	// Optional exact position from a 3D planner. Position remains the corresponding 2D footprint
	// coordinate so the existing map and directions continue to use the same route.
	FVector WorldPosition = FVector::ZeroVector;
	bool bHasWorldPosition = false;
	bool bIsDoorway = false;
	// Position is local to this building. Outdoor points retain a coordinate owner too.
	FString BuildingId;
};

struct FNavigationRouteResult
{
	TArray<FNavigationRoutePoint> Points;
	FString Error;
	FNavigationRouteMetrics Metrics;
};

// A place the route has to pass on the way from the Start to the Destination, in any building or outside. Its Point carries the
// building and the world position, as the Start and Destination do.
struct FNavigationStop
{
	FNavigationRoutePoint Point;
	FString BuildingId;
	FString RoomOptionLabel;
	FString RoomId;
};

// The stretch of a route that is being shown when it is gone through a step at a time: the route points from FirstPointIndex to
// LastPointIndex (the same point when the step is only a place). The rest of the route is drawn faint.
struct FNavigationRouteFocus
{
	int32 FirstPointIndex = INDEX_NONE;
	int32 LastPointIndex = INDEX_NONE;
	bool IsSet() const { return FirstPointIndex != INDEX_NONE; }
};

// One section of a journey through stops: the stretch from one waypoint (the Start or a stop) to the next (a stop or the
// Destination). The ranges refer to the one combined list of route points, so the map and the 3D view can draw a single route
// and still tell the sections apart; a leg begins at the point where the one before it ended.
struct FNavigationRouteLeg
{
	int32 FirstPointIndex = INDEX_NONE;
	int32 LastPointIndex = INDEX_NONE;
	FString FromLabel;
	FString ToLabel;
};

struct FNavigationRoutePreferences
{
	bool bAllowLift = true;
	bool bAllowStairs = true;
	bool bAllowEscalator = true;
	bool Allows(EInteriorNavNodeType Type) const
	{
		return Type == EInteriorNavNodeType::Elevator ? bAllowLift : Type == EInteriorNavNodeType::Stairs ? bAllowStairs
			: Type == EInteriorNavNodeType::Escalator ? bAllowEscalator : true;
	}
};

// The route part of layout validation (can a person get from outside to every room?), done in slices so a large campus does not
// freeze the editor: call Step each frame with a little time until it returns true. Findings go to the report as they are made.
class INNAVI_API FNavigationLayoutCheck
{
public:
	FNavigationLayoutCheck(const ABuildingGenerator& Generator, const AInteriorGenerator& Interior, const FString& ScopeBuildingId);
	~FNavigationLayoutCheck();
	// Works for about BudgetSeconds (at least one small step); true once the check is over. The result does not depend on how it was sliced.
	bool Step(double BudgetSeconds, LayoutValidation::FReport& Report);
	// 0 to 1, and in words what the check is doing now.
	float GetProgress() const;
	FString GetPhase() const;

private:
	struct FImpl;
	TUniquePtr<FImpl> Impl;
};

// Finding one route between two points (FNavigationRoutePlanner::FindCampusRoute) in slices, for the same reason: on a large
// campus it takes seconds. Step it each frame with a little time until it returns true, then read the result.
class INNAVI_API FNavigationRouteJob
{
public:
	FNavigationRouteJob(const ABuildingGenerator& Generator, const AInteriorGenerator& Interior, const FNavigationRoutePoint& Start,
		const FNavigationRoutePoint& Destination, const FNavigationRoutePreferences& Preferences = FNavigationRoutePreferences());
	~FNavigationRouteJob();
	// Joins the graph of the buildings on a worker thread, at full speed, instead of a few milliseconds a frame on the calling thread: on a phone the slices
	// stretched ten seconds of work to forty. Only for a job whose buildings nobody changes or destroys while it runs (the phone app reads its project into
	// a world of its own); the editor's live buildings must keep the slices, which check for a change every one. Call before the first Step.
	void AllowWorkerThread();
	// Works for about BudgetSeconds (at least one small step); true once the search is over. The result does not depend on how it was sliced.
	bool Step(double BudgetSeconds);
	// Whether a route was found; the route, or why not (Error), is in GetResult.
	bool Succeeded() const;
	const FNavigationRouteResult& GetResult() const;
	// 0 to 1, and in words what the search is doing now.
	float GetProgress() const;
	FString GetPhase() const;
	// True when the route was found without the outside: a trip within one building that nothing outside could have shortened.
	// Such a search skips the work of the outdoor graph, which is most of the work on a large campus.
	bool WasIndoorOnly() const;

private:
	struct FImpl;
	TUniquePtr<FImpl> Impl;
};

// Prepares the selected backend's meshes and connector paths (or legacy visibility graph) before anyone asks for a route.
// This is independent of the route's start and destination and can be kept between queries. The buildings are read now, on the calling thread and
// quickly; the joining runs on a worker thread and keeps its result in the graph cache, which every later route (FNavigationRouteJob, FindCampusRoute)
// finds ready. A route that is asked for while this is working waits for it to finish instead of joining the same graph a second time.
//
// The buildings and the generators they belong to must stay as they are until IsDone(): the worker reads them. Destroying this stops it at its next batch.
// It makes the graph for routes that allow every lift, stair and escalator, the default.
class INNAVI_API FNavigationGraphWarmup
{
public:
	FNavigationGraphWarmup(const ABuildingGenerator& Generator, const AInteriorGenerator& Interior,
		const FNavigationRoutePreferences& Preferences = FNavigationRoutePreferences());
	~FNavigationGraphWarmup();
	// True once the worker has stopped (finished, nothing to build, or told to stop).
	bool IsDone() const;
	// True when the graph was built and kept.
	bool WasKept() const;
	// Tells the worker to stop at its next batch; the destructor does this and waits.
	void Cancel();

private:
	struct FImpl;
	TUniquePtr<FImpl> Impl;
};

// Routes through the authored floor geometry. It leaves Jiahao's graph storage untouched;
// a future navigation service can replace this planner while keeping the UI contract.
class INNAVI_API FNavigationRoutePlanner
{
public:
	// Default: polygon NavMesh + Detour A*. 0/Dijkstra remains available for comparisons.
	// Also selectable with the console variable innavi.NavigationBackend (0 or 1).
	static ENavigationRouteBackend GetBackend();
	static void SetBackend(ENavigationRouteBackend Backend);
	// Uses the selected routing backend, without switching buildings or changing layout data. All at once; see FNavigationLayoutCheck.
	static void ValidateLayoutConnectivity(const ABuildingGenerator& Generator, const AInteriorGenerator& Interior,
		const FString& ScopeBuildingId, LayoutValidation::FReport& Report);
	static bool FindCampusRoute(const ABuildingGenerator& Generator, const AInteriorGenerator& Interior,
		const FNavigationRoutePoint& Start, const FNavigationRoutePoint& Destination, FNavigationRouteResult& OutResult,
		const FNavigationRoutePreferences& Preferences = FNavigationRoutePreferences());
	// Find an interior destination with actual planner clearance, including for concave rooms.
	static bool FindRoomDestination(const ABuildingGenerator& Generator, const AInteriorGenerator& Interior,
		const FString& BuildingId, int32 Floor, const TArray<FVector2D>& Polygon, FVector2D& OutPosition,
		const FVector2D* PreferredPosition = nullptr);
	static bool IsValidPoint(const APolyBuilding& Building, const AInteriorGenerator& Interior,
		float Scale, int32 Floor, FVector2D Point, FString& OutError);

	static bool FindRoute(const APolyBuilding& Building, const AInteriorGenerator& Interior,
		float Scale, int32 StartFloor, FVector2D Start, int32 DestinationFloor,
		FVector2D Destination, FNavigationRouteResult& OutResult);

	// Routing data independent of the start and destination is kept between queries: meshes and connector paths for NavMesh,
	// or the legacy visibility graph. It is keyed by the backend and everything it is made from
	// (the geometry, doors, connectors and entrances read for the route, and the scale), and made again when any of that changes. These say
	// how often it was found and how often it had to be built; Clear forgets it (and the counts).
	static int32 GetGraphCacheHits();
	static int32 GetGraphCacheMisses();
	static void ClearGraphCache();

	// The kept graph can also live in files, so that even the first route after the app starts does not have to join the graph: it is read from the file
	// (a few MB, well under a second) when it is not in memory, and every graph that is built is written to a file in the background. A file is named by
	// the same key as the graph in memory (everything it is made from) and by the version of the way graphs are made, so a file of other data, or of an
	// older version of the planner, is simply not found, and a file that cannot be read (cut off, damaged) is ignored and the graph is built as before.
	//   SavedDirectory: where files are written, and read from (the app's own storage).
	//   ShippedDirectory: where files that were made beforehand and come with the app are read from (Data/RouteGraphs); never written.
	// Either may be empty. Off until this is called (the tests and the editor do not use files).
	static void SetGraphFiles(const FString& SavedDirectory, const FString& ShippedDirectory);
	// Waits until the files that are being written are written (for the tests, and before the app is closed by a tool).
	static void WaitForGraphFiles();
	// How many graphs were read from files since the cache was last cleared.
	static int32 GetGraphFileReads();
};
