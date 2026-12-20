#pragma once

#include "CoreMinimal.h"

// What the phone app's screens may ask for. A screen never reaches into AInteriorGenerator, the route planner or the project files: it asks an
// IMobileNavSource. FMobileMockSource answers with the design team's prototype data; FMobileRealSource reads project data, and no
// screen changes when it does. See docs/design/mobile-app-data-interface.md.

namespace MobileNav
{
	// How fast a person walks, for turning metres into minutes.
	inline constexpr double WalkingMetresPerSecond = 1.2;
}

struct FMobileSite
{
	FString Id;
	FString Name;
	// What the top bar calls it, when that is shorter ("SIT Campus"); empty = Name.
	FString ShortName;
	// "Learning & community spaces", "Campus demo . Schematic maps"
	FString Subtitle;
	int32 BuildingCount = 1;
	int32 LevelCount = 1;
	// "2.4 km", or "Demo"
	FString DistanceLabel;
	// The picture of the site on its Explore card: the project's cover (Data/Covers/<file name>.png, chosen in the project library of the editor). Empty:
	// the card draws its own placeholder.
	FString CoverPath;
};

struct FMobileLevel
{
	// The level's number in the building (what the planner knows).
	int32 Level = 1;
	// What the person sees: "L1", "L2M".
	FString Label;
};

struct FMobileBuilding
{
	FString Id;
	FString Name;
	TArray<FMobileLevel> Levels;
};

struct FMobilePlace
{
	FString Id;
	FString Name;
	// What is printed on the door: "E2-01-101", "#01-102". Empty when the data has no door number (a room's internal id is not one): the
	// screens then show the place without it. It is still searched when it is not empty.
	FString Code;
	FString SiteId;
	FString BuildingId;
	FString BuildingName;
	int32 Level = 1;
	FString LevelLabel;
	// What the list and the filters show: "Learning", "Facilities", "Dining".
	FString Category;
	// The room's type in the editor (RoomTypes.h), when it has one.
	FString RoomType;
	TArray<FString> Tags;
	// Where it is on its level's map (the building's own footprint units).
	FVector2D Position = FVector2D::ZeroVector;
	bool bAvailable = true;
	// Empty when there is no photo.
	FString PhotoPath;
	FString Description;

	// "E2 . L1": what the list groups places by.
	FString GroupLabel() const;

	// "<code> . <rest>", or just "<rest>" when the place has no code.
	FString WithCode(const FString& Rest) const { return Code.IsEmpty() ? Rest : Code + TEXT(" · ") + Rest; }
};

struct FMobilePlaceFilter
{
	// Empty = every category.
	TArray<FString> Categories;
	bool bAvailableOnly = false;
	// Empty / INDEX_NONE = anywhere.
	FString BuildingId;
	int32 Level = 0; // 0 = any level (0 is not a level: -1 is B1)
};

// Which ways between levels a person will take; every one is on unless switched off. "Use lift only" is the lift alone.
struct FMobileRoutePreferences
{
	bool bAllowLift = true;
	bool bAllowStairs = true;
	bool bAllowEscalator = true;
	// The person chose "Wheelchair accessible" (which is the lift only): it is told apart from the lift alone, which is where the app starts.
	bool bWheelchair = false;

	static FMobileRoutePreferences LiftOnly()
	{
		FMobileRoutePreferences Preferences;
		Preferences.bAllowStairs = false;
		Preferences.bAllowEscalator = false;
		return Preferences;
	}
};

struct FMobileRouteRequest
{
	// Empty = "My location".
	FString FromPlaceId;
	FString ToPlaceId;
	// More destinations after ToPlaceId, in order (the prototype's "Add stop"): the walk goes from the start to ToPlaceId, then to each of these. The sources
	// plan one leg at a time (From and To), so they do not read this; the screen plans a leg for each destination.
	TArray<FString> StopPlaceIds;
	FMobileRoutePreferences Preferences;
	// Where "My location" is, when the route starts from it: a building and level of the site (empty and INDEX_NONE = the door of the
	// destination's building, on level 1).
	FString MyLocationBuildingId;
	int32 MyLocationLevel = 0; // 0 = not set (0 is not a level: -1 is B1)
	// The device has a GPS fix and it is not in any building of the site: My location is not on the map, so a start has to be chosen (the screen does not plan
	// a route from My location then, and the From drop-down says "Choose a starting point").
	bool bMyLocationUnavailable = false;
};

enum class EMobileStepKind : uint8
{
	Straight,
	TurnLeft,
	TurnRight,
	TakeLift,
	TakeStairs,
	TakeEscalator,
	ExitBuilding,
	EnterBuilding,
	Arrive,
	TurnAround,
	PassDoor,
	ChangeFloor,
};

struct FMobileStep
{
	EMobileStepKind Kind = EMobileStepKind::Straight;
	// "Follow the corridor", "Take the lift to L2", "You have arrived: Study lounge".
	FString Text;
	FString BuildingId;
	// The building's name, for the label of the step; BuildingId is the app's own id and not for people to read.
	FString BuildingName;
	int32 Level = 1;
	FString LevelLabel;
	double Metres = 0.0;
	FVector2D Position = FVector2D::ZeroVector;

	// An exit through a link door goes directly into another building.
	bool bIndoorLink = false;

	// Where the step is, as a label: "Building A · L2" (the id only when the source gave no name).
	FString WhereText() const { return (BuildingName.IsEmpty() ? BuildingId : BuildingName) + TEXT(" · ") + LevelLabel; }
};

// One point of the route, for drawing it on the map.
struct FMobileRoutePoint
{
	FString BuildingId;
	int32 Level = 1;
	FVector2D Position = FVector2D::ZeroVector;
};

// ---- What the map draws ----

// A room on a level's map. It is a place when PlaceId is not empty (a corridor or a store room may not be).
struct FMobileMapRoom
{
	FString PlaceId;
	FString Name;
	FString Category;
	bool bAvailable = true;
	// Counter-clockwise, in the level's own units.
	TArray<FVector2D> Polygon;
};

enum class EMobileConnectorKind : uint8
{
	Lift,
	Stairs,
	Escalator,
};

struct FMobileMapConnector
{
	EMobileConnectorKind Kind = EMobileConnectorKind::Lift;
	FVector2D Position = FVector2D::ZeroVector;
};

// One level of one building, to draw as a floor plan.
struct FMobileLevelMap
{
	FString BuildingId;
	int32 Level = 1;
	TArray<FVector2D> Outline;
	TArray<FMobileMapRoom> Rooms;
	TArray<FMobileMapConnector> Connectors;
	// Where people come in, on the ground level.
	FVector2D Entrance = FVector2D::ZeroVector;
	// False when the project has no mapped starting point on this level. No positioning is inferred.
	bool bHasEntrance = true;
	// How many units of this plan (and of the campus map) make a metre of floor: the real projects are drawn in metres (1); the prototype's schematic
	// plans are in screen units, so their source says how many make a building of about fifty metres. The map's start scale and the size of its icons use it.
	double UnitsPerMetre = 1.0;
};

// The site seen from above: its buildings (and the things between them), in the site's own units.
struct FMobileCampusBuilding
{
	FString BuildingId;
	FString Name;
	TArray<FVector2D> Outline;
	// Converts this building's local map/route coordinates to the campus coordinate frame.
	FVector2D Offset = FVector2D::ZeroVector;
};

struct FMobileCampusFeature
{
	// "Courtyard", "Pond"
	FString Name;
	TArray<FVector2D> Outline;
};

struct FMobileCampusMap
{
	TArray<FMobileCampusBuilding> Buildings;
	TArray<FMobileCampusFeature> Features;
	double UnitsPerMetre = 1.0;
};

struct FMobileRoute
{
	bool bFound = false;
	// Why there is no route, in words for a person.
	FString Error;
	double Metres = 0.0;
	int32 Minutes = 0;
	TArray<FMobileStep> Steps;
	TArray<FMobileRoutePoint> Points;
};

class INNAVI_API IMobileRouteJob
{
public:
	virtual ~IMobileRouteJob() = default;
	// Returns true once OutRoute is ready. Run on the game thread.
	virtual bool Step(double BudgetSeconds, FMobileRoute& OutRoute) = 0;
};

class INNAVI_API IMobileNavSource
{
public:
	virtual ~IMobileNavSource() = default;

	// A line about the data for the app to show, when the data is not real ("All maps, places and positioning are simulated."); empty for real data.
	virtual FString GetDataNote() { return FString(); }
	virtual TArray<FMobileSite> ListSites() = 0;
	virtual TArray<FMobileBuilding> ListBuildings(const FString& SiteId) = 0;
	// The categories places of the site have, for the filters.
	virtual TArray<FString> ListCategories(const FString& SiteId) = 0;
	// Places of the site that match every word of the query (and the filter), in building, level and list order. An empty query is all of them.
	virtual TArray<FMobilePlace> SearchPlaces(const FString& SiteId, const FString& Query, const FMobilePlaceFilter& Filter) = 0;
	// False if there is no such place.
	virtual bool FindPlace(const FString& PlaceId, FMobilePlace& OutPlace) = 0;
	virtual FMobileRoute FindRoute(const FMobileRouteRequest& Request) = 0;
	// Sources that can answer immediately can leave this empty and use FindRoute.
	virtual TUniquePtr<IMobileRouteJob> BeginRoute(const FMobileRouteRequest& Request) { return nullptr; }
	// Gets ready, in the background, what the first route of the site would otherwise have to make (the route graph), so that the first route is quick. Step it
	// like a route; true means it is ready, and the route it gives is only a placeholder (it is not a route). A source with nothing to prepare returns null.
	virtual TUniquePtr<IMobileRouteJob> BeginWarmup(const FString& SiteId) { return nullptr; }
	// A level of a building as a floor plan; false if the site has no such level.
	virtual bool GetLevelMap(const FString& BuildingId, int32 Level, FMobileLevelMap& OutMap) = 0;
	// The site from above (a single building site has just that building).
	virtual FMobileCampusMap GetCampusMap(const FString& SiteId) = 0;
	// Geographic origin (latitude, longitude) for sites whose plan uses local meters.
	virtual TOptional<FVector2D> GetGeoOrigin(const FString& SiteId) { return {}; }
	// True when the plans of the site have north on their X axis and east on their Y axis, as the editor draws them with X up (the real projects): the map then
	// draws north at the top of the screen. False for plans drawn in screen units (the prototype's), which are shown as they are.
	virtual bool IsPlanNorthOnX() { return false; }
};

namespace MobileNav
{
	// Minutes to walk a distance, at least one.
	INNAVI_API int32 MinutesForMetres(double Metres);
}
