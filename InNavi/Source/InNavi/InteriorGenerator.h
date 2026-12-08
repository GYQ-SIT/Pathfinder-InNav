// Fill out your copyright notice in the Description page of Project Settings.

#pragma once

#include "CoreMinimal.h"
#include "HistorySnapshotText.h"
#include "GameFramework/Actor.h"
#include "InteriorEntrance.h"
#include "InteriorReferenceImage.h"
#include "InteriorTypes.h"
#include "InteriorUtility.h"
#include "InteriorGenerator.generated.h"

class ABuildingGenerator;
class AInteriorRoom;
class AInteriorConnectorMarker;
class APolyBuilding;
class FJsonObject;

// GC-safe wrapper so RoomsByFloor can be a TMap<int32, ...> - UHT doesn't support a TArray
// directly as a TMap value, but a UPROPERTY TArray inside a plain USTRUCT is fine.
USTRUCT()
struct FInteriorRoomList
{
	GENERATED_BODY()

	UPROPERTY()
	TArray<AInteriorRoom*> Rooms;
};

// What AInteriorGenerator::GenerateFloor did, or why it did nothing.
struct FFloorGenerationResult
{
	int32 RoomsCreated = 0;
	int32 DoorsCreated = 0;
	// Lifts and stairs placed new, and ones the building already had that now reach this floor.
	int32 ConnectorsPlaced = 0;
	int32 ConnectorsReused = 0;
	// Rooms the layout proposed that the editor's own checks turned down.
	int32 RoomsSkipped = 0;
	FString Error;
};

// Per-floor settings that outlive the JSON parse - needed so AddFloor knows what defaults to
// inherit for a brand new floor.
struct FInteriorFloorInfo
{
	float WallHeight = 280.f;
	float WallThickness = 20.f;
	// What the floor is called besides its number ("Mezzanine", "Lobby level"); empty for none (PAT-203). Only a label: the floor keeps its level.
	FString Name;
	// No outer wall on this floor (PAT-205): the building's outline is open, so it can be walked through anywhere on the ground floor.
	bool bOpen = false;
};

DECLARE_MULTICAST_DELEGATE(FOnInteriorNavigationLayoutChanged);

UCLASS()
class INNAVI_API AInteriorGenerator : public AActor
{
	GENERATED_BODY()

public:
	AInteriorGenerator();
	FOnInteriorNavigationLayoutChanged OnNavigationLayoutChanged;
	uint64 GetNavigationRevision() const { return NavigationRevision; }

	// (Re)generates a building's interior from whatever interior data is stored for it in the
	// currently loaded project (see BuildingGenerator::GetInteriorDataForBuilding - interior data
	// lives inside the same project file as the exterior building list, keyed to this specific
	// building in this specific project, not just an id string shared globally). Destroys whatever
	// this generator had loaded before, spawns one AInteriorRoom per room per floor, and syncs the
	// exterior shell's floor count to match (see APolyBuilding::SetFloorCount).
	// If the building has no interior data yet, this is not an error - it starts a blank interior
	// (0 floors) ready for AddFloor, same as a brand-new building.
	// Returns how many rooms were spawned, or -1 if the building itself doesn't exist.
	UFUNCTION(BlueprintCallable, Category = "Interior")
	int32 LoadInteriorForBuilding(const FString& BuildingId);

	// Serializes the currently loaded building's interior (all floors/rooms/openings/nav nodes) and
	// stashes it in BuildingGenerator via SetInteriorDataForBuilding, so a following
	// BuildingGenerator::SaveBuildingsToFile includes it. Call this before saving the project -
	// otherwise in-progress interior edits aren't reflected in the save. No-op if nothing is loaded.
	UFUNCTION(BlueprintCallable, Category = "Interior")
	void SyncInteriorToBuildingGenerator();
	// Detached live state for read-only tools; does not sync, save, or record history.
	TSharedRef<FJsonObject> CaptureInteriorSnapshot() const { return SerializeCurrentInterior(); }
	TSharedPtr<FJsonObject> CreateTranslatedInteriorCopy(const TSharedPtr<FJsonObject>& SourceInterior,const FVector2D& MoveOffset) const;
	// Destroys every currently-spawned room and forgets all floor/nav-node state, without loading
	// anything new - back to the state right after BeginPlay. Call this before starting a New
	// project or before BuildingGenerator::ClearAllBuildings, so this generator doesn't keep pointing
	// at rooms whose building actor is about to be destroyed.
	UFUNCTION(BlueprintCallable, Category = "Interior")
	void ClearLoadedInterior();
	// Room search data changes with edits, loads, history restoration, and live geometry previews.
	uint64 GetRoomSearchRevision() const { return RoomSearchRevision; }

	// Shows only the given floor's rooms, hides the rest.
	UFUNCTION(BlueprintCallable, Category = "Interior")
	void SetActiveFloor(int32 Level);

	UFUNCTION(BlueprintPure, Category = "Interior")
	int32 GetActiveFloor() const { return ActiveFloor; }

	// The levels that have a floor, from the lowest up (B2, B1, 1, 2 ... : the numbers go up with the height, and there is no 0).
	TArray<int32> GetFloorLevels() const;

	// The floor a building opens on: the ground floor (1) when it has it, else the floor nearest to the ground (a bridge on the third floor, a
	// car park under it). The main door is not tied to it: that is on the ground floor only.
	int32 GetOpeningLevel() const;

	// Gives the building the floors from NewFirstLevel up to NewLastLevel (both included, see LayoutValidation::LevelAfter: no level 0). Floors
	// outside the range are removed together with their rooms, walls, lifts, stairs and doors in the outer wall; new floors are empty and take
	// the wall height and thickness of the nearest floor. The exterior shell follows. Returns false when no interior is loaded or a level does not
	// exist; a range with the last level below the first becomes the one floor.
	UFUNCTION(BlueprintCallable, Category = "Interior")
	bool SetLevelRange(int32 NewFirstLevel, int32 NewLastLevel);

	// Wall thickness is stored per floor in world units. Navigation uses this to build an accurate
	// clearance boundary around the authored wall centre lines instead of assuming every floor has
	// the default thickness.
	float GetWallThicknessForFloor(int32 Level) const;

	// Adds a new, empty floor above the shell of the currently loaded
	// building, and grows the exterior shell to match (APolyBuilding::SetFloorCount) - the new
	// floor has no rooms yet, Phase 3's drawing tools are what would populate it.
	// WallHeight/WallThickness default to the topmost existing floor's values (or 280/20 if this
	// is the first floor). Switches the active floor to the new one.
	// Returns the new floor's level, or 0 (which is no level) if there is no interior loaded or the building is at its highest level.
	UFUNCTION(BlueprintCallable, Category = "Interior")
	int32 AddFloor();

	// The same below the lowest floor: a new basement (or the floor under a bridge). Returns the new level, or 0 when it cannot be added.
	UFUNCTION(BlueprintCallable, Category = "Interior")
	int32 AddFloorBelow();

	// Removes the highest or the lowest floor of the building with everything on it (see SetLevelRange). A floor in the middle cannot go: the
	// floors above it would have to change their numbers, and a floor is known by its number (doors to other buildings, lifts, bookmarks).
	// Refuses to remove the last remaining floor. Returns true on success.
	UFUNCTION(BlueprintCallable, Category = "Interior")
	bool RemoveFloor(int32 Level);

	UFUNCTION(BlueprintPure, Category = "Interior")
	FString GetLoadedBuildingId() const { return LoadedBuildingId; }

	// Plan A-for-interiors: builds a room on the currently active floor of the currently loaded
	// building from a freehand-drawn footprint (reuses the active floor's wallHeight/wallThickness;
	// no openings - those come later from the window/void tools). RoomId/RoomName are optional -
	// leave empty to auto-generate an id matching the {Building}-{Floor:2}-{Room:2} convention.
	// Fails (returns nullptr) if nothing is loaded, the footprint is invalid/self-intersecting, or
	// RoomId is already taken - OutError is set to the specific reason (see IsValidPoint's own
	// convention) so the caller can show the real cause instead of guessing among several.
	UFUNCTION(BlueprintCallable, Category = "Interior")
	AInteriorRoom* CreateRoomFromFootprint(const TArray<FVector2D>& Footprint,const FString& RoomId,const FString& RoomName,bool bIsPublic,bool bRequiresKey,bool bAllowOverlap, FString& OutError);
	// Clipboard creation includes tags in the same undo snapshot as the new room.
	AInteriorRoom* CreateRoomFromFootprintWithTags(const TArray<FVector2D>& Footprint, const FString& RoomId,
		const FString& RoomName, bool bIsPublic, bool bRequiresKey, bool bAllowOverlap, FString& OutError, const TArray<FString>& InTags,
		const FString& InRoomType = FString(), TArray<FInteriorOpening> CopiedOpenings = {}, ERoomTransitPolicy TransitPolicy = ERoomTransitPolicy::Automatic);

	// Builds a standalone open wall/partition line on the active floor - same id/floor rules as
	// CreateRoomFromFootprint, but the points aren't closed into a loop (at least 2 points, not 3)
	// and there's no name/access/key to set. Shares the same room id namespace (PeekNextRoomId/
	// UsedRoomIds) - a wall is just an open-loop room as far as ids are concerned. OutError - see
	// CreateRoomFromFootprint's own comment.
	UFUNCTION(BlueprintCallable, Category = "Interior")
	AInteriorRoom* CreateWallFromPoints(const TArray<FVector2D>& Points, const FString& WallId, FString& OutError);
	// Also accepts a partial path (one point) for validation while drawing. A simple loop may end at its start.
	bool ValidateWallPath(const TArray<FVector2D>& Points, FString& OutError, bool bDrawingRoom = false) const;
	AInteriorRoom* CreateWallFromPoints(const TArray<FVector2D>& Points, const FString& WallId, FString& OutError,
		TArray<FInteriorOpening> CopiedOpenings, const FString& WallName);

	// The id CreateRoomFromFootprint would auto-generate right now if given an empty RoomId -
	// exposed so UI can show it as a placeholder/default in the "Create Room" form.
	UFUNCTION(BlueprintPure, Category = "Interior")
	FString PeekNextRoomId() const;

	// Removes a single room/wall by id, on whichever floor it's on - destroys its actor and forgets
	// its id (so it can be reused). Only ever removes something tracked here (a room or standalone
	// wall); the exterior building outline is a separate actor (APolyBuilding) this never touches.
	// Returns false if no room/wall with that id currently exists.
	UFUNCTION(BlueprintCallable, Category = "Interior")
	bool DeleteRoom(const FString& RoomId);

	// Rescales a room/wall's existing footprint to fit new bounding-box dimensions (NewWidth along
	// X, NewDepth along Y, same pre-scale units as everything else), keeping it centered where it
	// currently is. Works for any room/wall regardless of how it was created (prefab or freehand) -
	// it's a bounding-box stretch of whatever points are already there, not tied to a particular
	// shape. Straight walls preserve their zero dimension. Rooms need at least 0.5 m per axis;
	// open walls need a span of at least 0.5 m. Invalid or obstructed dimensions are rejected.
	UFUNCTION(BlueprintCallable, Category = "Interior")
	bool ResizeRoom(const FString& RoomId, float NewWidth, float NewDepth, bool bRecordHistory = true);
	bool ResizeRoomToBounds(const FString& RoomId, FVector2D Position, FVector2D Size, bool bRecordHistory = true);
	// True when ResizeRoomToBounds with these bounds would keep the room inside the building's outline. Changes nothing; the resize drag uses it to stop at the wall (PAT-190).
	bool DoesResizeStayInsideBuilding(const FString& RoomId, FVector2D Position, FVector2D Size) const;

	// Moves one corner of a room (or one point of a wall) and leaves the others where they are, so a rectangle can become a trapezoid without being
	// drawn again. Refused (false, nothing changes) when the new shape would have corners on top of each other, cross itself, leave the building,
	// overlap another room or wall, wall in a lift/stair/escalator, or leave a door without room on its wall. bRecordHistory false is for a drag,
	// which records one history step itself when it ends.
	bool MoveRoomVertex(const FString& RoomId, int32 VertexIndex, FVector2D NewPosition, bool bRecordHistory = true);
	// Whether the floor is open (has no outer wall), and setting it: the wall ring of that floor goes (or comes back) in the 3D view and, for the ground
	// floor, the whole outline becomes a way in for routes. One Undo step; false when the floor does not exist or nothing changed.
	// The floor's own name (empty if it has none) and giving it one; one Undo step. Names are trimmed and cut at 40 characters.
	FString GetFloorName(int32 Level) const { const FInteriorFloorInfo* Info = FloorInfoByLevel.Find(Level); return Info ? Info->Name : FString(); }
	bool SetFloorName(int32 Level, const FString& NewName);
	bool IsFloorOpen(int32 Level) const { const FInteriorFloorInfo* Info = FloorInfoByLevel.Find(Level); return Info && Info->bOpen; }
	bool SetFloorOpen(int32 Level, bool bOpen);

	// ---- Utility points (PAT-193) ----
	const TArray<FInteriorUtility>& GetUtilities() const { return Utilities; }
	const FInteriorUtility* FindUtility(const FString& Id) const;
	// Places one on a floor, inside the building's outline. Returns its id, or an empty string with the reason in OutError. One Undo step.
	FString AddUtility(int32 Level, const FString& Type, const FString& Name, FVector2D Position, FString* OutError = nullptr);
	// Moves it (to a spot inside the outline). Records no Undo step: a drag moves it many times and records once when it ends.
	bool MoveUtility(const FString& Id, FVector2D Position, FString* OutError = nullptr);
	// Renames it and/or changes its type; false when nothing changed. One Undo step.
	bool SetUtilityDetails(const FString& Id, const FString& Name, const FString& Type);
	bool RemoveUtility(const FString& Id);

	// ---- Reference image (PAT-201): a PNG under the 2D drawing of a floor, at most one per floor ----
	const FInteriorReferenceImage* GetReferenceImage(int32 Level) const { return ReferenceImages.Find(Level); }
	// Sets or replaces the floor's image. False when the floor does not exist, the image cannot be kept (see InteriorReferenceImage::Normalize) or nothing changed.
	// One Undo step.
	bool SetReferenceImage(int32 Level, FInteriorReferenceImage Image);
	bool RemoveReferenceImage(int32 Level);
	// A picture being dragged or scaled with the mouse: the image changes at once, with no Undo step each time (a step per mouse move would be hundreds).
	// CommitReferenceImageEdit makes the one step when the drag ends.
	bool PreviewReferenceImage(int32 Level, FInteriorReferenceImage Image);
	void CommitReferenceImageEdit();

	// PAT-200: a copy of a room or wall on another floor, in the same place: same outline, doors and windows, type, tags and flags. It gets its own
	// id and a name made unique the way a pasted room's is ("Lift lobby (1)"). Refused with the reason in OutError when it does not fit there (another
	// room or wall, a lift or stair in the way). The active floor is left as it was. No history step of its own: the caller batches the copies
	// (BeginHistoryBatch / EndHistoryBatch).
	AInteriorRoom* DuplicateRoomToFloor(const FString& RoomId, int32 TargetLevel, FString& OutError);

	// The geometry part of the same question, without changing anything: would the corner be allowed there? (Whether a door still fits on its wall is
	// only known when the move is made.) A corner drag uses it to stop at the last allowed spot.
	bool CanMoveRoomVertex(const FString& RoomId, int32 VertexIndex, FVector2D NewPosition) const;

	// Why the last connector placement check said no, in words that name the floor and what is in the way there ("Floor 2: it overlaps the wall of
	// room 'Lab'."). Empty after a yes. Reading it clears it, so a later failure for another reason never shows an old one (PAT-206).
	FString ConsumeConnectorFailure() const;

	// The closed room on Level that stands around Position and has no door (a window or a void is no way in), or null. A lift, stair or escalator in
	// such a room cannot be reached, which the editor tells the user without blocking the placement (PAT-204).
	const AInteriorRoom* FindEnclosingRoomWithoutDoor(FVector2D Position, int32 Level) const;

	// Rotates a room/wall's footprint by DeltaDegrees around its own bounding-box center (positive
	// = counter-clockwise). Rejects (no-op, returns false) if the rotated footprint would extend
	// outside the building's outline or overlap another room/wall - checked every call (i.e. every
	// tick while a rotation key is held), same as ResizeRoom/MoveRoom's boundary check. Does NOT
	// check against connectors (elevator/stairs/escalator) - rotating through one is allowed
	// mid-gesture; see CommitRoomRotation for the deferred check applied once the key is released.
	UFUNCTION(BlueprintCallable, Category = "Interior")
	bool RotateRoom(const FString& RoomId, float DeltaDegrees);

	// Call once when a rotation gesture ends (a rotation key is released) - reverts the room to
	// FallbackFootprint if it ended up walling in a connector (elevator/stairs/escalator), the one
	// check RotateRoom itself intentionally skips mid-gesture. Mirrors CommitRoomMove's role for a
	// drag. Returns false (and reverts) if blocked, or if RoomId doesn't exist.
	UFUNCTION(BlueprintCallable, Category = "Interior")
	bool CommitRoomRotation(const FString& RoomId, const TArray<FVector2D>& FallbackFootprint);

	// Replaces a room/wall's footprint wholesale with NewFootprint (same pre-scale units as
	// everything else, same point count/winding expected - this is a translate, not a reshape) -
	// what dragging a selected room on the 2D floor plan canvas calls, recomputing the whole
	// footprint fresh each move from a drag-start snapshot (see UInteriorFloorPlanWidget) rather
	// than accumulating small per-frame deltas, so dragging doesn't drift. Rejects (returns false,
	// leaves the room where it was) a footprint that would extend outside the building's own outline
	// - checked on every call, so a drag simply can't push a room past the building's wall, even
	// momentarily. Does NOT check for overlap with other rooms/walls - that's allowed while
	// dragging, and only enforced once the drag ends (see CommitRoomMove). Returns false if no room
	// with that id exists.
	UFUNCTION(BlueprintCallable, Category = "Interior")
	bool MoveRoom(const FString& RoomId, const TArray<FVector2D>& NewFootprint);

	// Call once when a room drag ends: if the room's current footprint now overlaps another
	// room/wall on the same floor (allowed to happen transiently while dragging - see MoveRoom),
	// reverts it to FallbackFootprint (the drag-start snapshot) and returns false; otherwise leaves
	// it where it was dropped and returns true. Returns false if no room with that id exists.
	// bNudgeToFreeSpot (PAT-194): instead of reverting, a room dropped on another goes to the nearest spot beside it (touching, a shared wall) that is
	// inside the building and clear of everything; OutNudgedBeside then names what it was moved beside. It still reverts when no such spot exists.
	bool CommitRoomMove(const FString& RoomId, const TArray<FVector2D>& FallbackFootprint, bool bNudgeToFreeSpot = false, FString* OutNudgedBeside = nullptr);

	// Moves Footprint (a room or wall about to be placed, on the active floor) the shortest way along X or Y to where it overlaps nothing, stays inside
	// the building and walls in no lift or stair; it then touches what it was moved beside. True when it was already clear or has been moved; false
	// (Footprint unchanged) when there is no such spot nearby. OutBlockerName names the first room it was moved away from.
	bool NudgeFootprintClear(TArray<FVector2D>& Footprint, bool bClosed, const FString& IgnoreRoomId, FString* OutBlockerName = nullptr) const;

	// Snapping: finds the closest point, across every edge of every OTHER room/wall on Level
	// (RoomIdToExclude skips one room's own edges, e.g. so a room being dragged doesn't snap to
	// itself) plus the currently-loaded building's own exterior outline - not just each edge's
	// endpoints, so this snaps to the middle of a wall as well as a corner - to any point in
	// Footprint, within ToleranceFootprintUnits. If one exists, returns the offset that would shift
	// Footprint so that point lands exactly on it (add it to every point in Footprint). Used both
	// for a single point (P-mode's next click) and a whole room's footprint (dragging - see
	// UInteriorFloorPlanWidget). Returns false (OutSnapOffset left untouched) if nothing is within
	// tolerance.
	UFUNCTION(BlueprintCallable, Category = "Interior")
	bool FindSnapOffset(int32 Level, const TArray<FVector2D>& Footprint, const FString& RoomIdToExclude, float ToleranceFootprintUnits, FVector2D& OutSnapOffset) const;

	// Adds a fixed-size door to RoomId's EdgeIndex, centered at OffsetWorldUnits along that edge
	// (world units, matching FInteriorOpening::Offset - the "add door" tool on the 2D floor plan
	// canvas already clamps this so the door fits within the edge). InputId is set automatically to
	// RoomId (the door's own owning room - that's the "input" side by definition); ConnectsTo is
	// left blank, filled in later via a door properties panel (see SetDoorConnectsTo). Returns the
	// new door's id, or an empty string if no room with that id exists.
	UFUNCTION(BlueprintCallable, Category = "Interior")
	FString AddDoorToRoom(const FString& RoomId, int32 EdgeIndex, float OffsetWorldUnits);

	// Removes a single door from RoomId by its own id (independent of DeleteRoom - the room itself
	// is untouched, only that one opening goes away and the wall becomes solid there again). Returns
	// false if the room or the door within it doesn't exist.
	UFUNCTION(BlueprintCallable, Category = "Interior")
	bool DeleteDoor(const FString& RoomId, const FString& DoorId);

	// Slides an existing door to a new position along the same edge it's already on
	// (NewOffsetWorldUnits, world units, matching FInteriorOpening::Offset) - the caller (dragging a
	// door on the 2D floor plan canvas) is responsible for clamping this so it stays within the
	// edge. Returns false if the room or the door within it doesn't exist.
	UFUNCTION(BlueprintCallable, Category = "Interior")
	bool MoveDoor(const FString& RoomId, const FString& DoorId, float NewOffsetWorldUnits);

	// Reads RoomId's DoorId opening's full data - for a door properties panel to populate its fields.
	// Returns false (OutOpening left untouched) if the room or the door within it doesn't exist.
	UFUNCTION(BlueprintCallable, Category = "Interior")
	bool GetDoorOpening(const FString& RoomId, const FString& DoorId, FInteriorOpening& OutOpening) const;

	// Sets a door's ConnectsTo ("output" - the room/corridor/exterior id on the other side of the
	// door, as opposed to InputId, which is always the room the door itself belongs to). Returns
	// false if the room or the door within it doesn't exist.
	UFUNCTION(BlueprintCallable, Category = "Interior")
	bool SetDoorConnectsTo(const FString& RoomId, const FString& DoorId, const FString& NewConnectsTo);

	// Renames a room/wall (the human-readable RoomName, distinct from its auto-generated RoomId -
	// see AInteriorRoom::RoomName). Returns false if no room with that id exists.
	UFUNCTION(BlueprintCallable, Category = "Interior")
	bool SetRoomName(const FString& RoomId, const FString& NewName);

	// True when a room or wall of this building (any floor) already has this name (not case sensitive).
	bool IsRoomNameTaken(const FString& Name) const;

	// The name itself when it is free; otherwise the next free one with the number in brackets: "Room" -> "Room (1)" -> "Room (2)", and "Lobby 14" ->
	// "Lobby 14 (1)" (the brackets keep a copy apart from rooms that are simply numbered). A copy of "Room (2)" counts on from there. Used when a room
	// is created or pasted, so a copy never repeats a name (the door "Connects to" lookup resolves a room by its name).
	FString MakeUniqueRoomName(const FString& Desired) const;

	UFUNCTION(BlueprintCallable, Category = "Interior")
	bool SetRoomTags(const FString& RoomId, const TArray<FString>& InTags);
	UFUNCTION(BlueprintPure, Category = "Interior")
	TArray<FString> GetRoomTags(const FString& RoomId) const;

	// Fills the active floor, which must have no rooms or walls yet, with rooms along its outer wall and a core (two lifts, a stair and a
	// toilet either side) beside each door in the outer wall on that floor (see FloorLayout.h). If the building already has lifts and stairs
	// they are used as they are, and reach this floor. The same Seed gives the same result. All of it is one undo step. Returns false, with
	// OutResult.Error, when nothing was generated.
	bool GenerateFloor(int32 Seed, FFloorGenerationResult& OutResult);

	// Whether the floor slabs in 3D show each room's type colour (the 2D plan's Colours button switches both). Applies to every room now and later.
	void SetRoomColoursVisible(bool bVisible);
	bool bRoomColoursVisible = true;

	// A room's type (see RoomTypes.h); a value that is not on the list is stored as Other. False if the room is missing or is a wall.
	bool SetRoomType(const FString& RoomId, const FString& NewType);
	bool SetRoomTransitPolicy(const FString& RoomId, ERoomTransitPolicy Policy);
	ERoomTransitPolicy GetRoomTransitPolicy(const FString& RoomId) const;
	FString GetRoomType(const FString& RoomId) const;

	// Reads a room's current human-readable name - for a room properties panel to populate its
	// field. A plain getter with no side effects, so this is BlueprintPure (no exec pins needed).
	// Returns an empty string if no room with that id exists.
	UFUNCTION(BlueprintPure, Category = "Interior")
	FString GetRoomName(const FString& RoomId) const;

	// Whether RoomId is an actual closed room (true) or an open standalone wall (false, drawn via
	// draw-wall mode) - rooms and walls share this same id namespace/class (see AInteriorRoom::
	// IsClosedLoop), so a properties panel needs this to tell them apart, e.g. to show "Wall
	// property" instead of "Room property" for a selected wall. Returns false (same as a wall) if
	// no room with that id exists.
	UFUNCTION(BlueprintPure, Category = "Interior")
	bool IsRoomClosedLoop(const FString& RoomId) const;

	// Nav nodes (Path Node/Elevator/Stairs/Escalator) for the currently loaded building, all
	// floors. Data format agreed with the navigation (NavMesh/NavLinks) team - see
	// FInteriorNavNode's own comment.
	UFUNCTION(BlueprintPure, Category = "Interior")
	const TArray<FInteriorNavNode>& GetNavNodes() const { return NavNodes; }

	// ---- Doors in the building's outer wall (see InteriorEntrance.h) ----
	// This building's own, saved with its interior and covered by undo.
	const TArray<FInteriorEntrance>& GetEntrances() const { return Entrances; }
	// The own doors plus the copies of the neighbouring buildings' Link doors that show here - everything to draw, select and route through.
	const TArray<FInteriorEntrance>& GetAllEntrances() const { return AllEntrances; }
	// A source identifies a mirrored entrance. An empty source identifies an owned entrance.
	// With no source specified, the ID must have exactly one match.
	const FInteriorEntrance* FindEntranceById(const FString& Id, const FString* SourceBuildingId = nullptr) const;
	// The Add door tool on the outer wall: puts a door in the outline at the point nearest FootprintPoint (which must be within
	// ToleranceFootprintUnits of the outline), on the active floor. Where it goes decides what it is:
	//  - Away from every other building's wall: a Main door, the way out - ground floor only.
	//  - Wholly where another building's outer wall is next to this one: a Link door to that building, on any floor both have. The other
	//    building shows the same door at the matching spot.
	// Anything in between, or on top of another door, is refused. Returns the new id, or empty with OutError saying why.
	FString AddEntranceAtPoint(const FVector2D& FootprintPoint, float ToleranceFootprintUnits, FString& OutError);
	// The active floor's closest door within ToleranceFootprintUnits of FootprintPoint, if any.
	const FInteriorEntrance* FindEntranceNear(const FVector2D& FootprintPoint, float ToleranceFootprintUnits) const;
	// Removes a door. A mirrored one is removed from the building it belongs to, which takes it from both.
	bool RemoveEntrance(const FString& Id, const FString* SourceBuildingId = nullptr);
	// Works out again which neighbouring buildings' Link doors show here (call after something else changed them).
	void RefreshMirroredEntrances();

	// Places an Elevator/Stairs/Escalator connector at Position (same pre-scale footprint units as
	// everything else), creating one FInteriorNavNode per floor listed in ConnectsToFloors, all
	// sharing a freshly-generated ConnectorGroupId (returned). All-or-nothing: every requested floor
	// is validated first (must exist, Position must be inside the building's outline and not inside
	// a wall's solid thickness there - being inside a room's open interior is fine, this only
	// rejects sitting inside the wall itself) - if any floor fails, nothing is created on any floor.
	// Returns an empty string on that kind of total failure.
	UFUNCTION(BlueprintCallable, Category = "Interior")
	FString PlaceConnectorNode(EInteriorNavNodeType Type, FVector2D Position, const TArray<int32>& ConnectsToFloors);

	// Removes every floor's FInteriorNavNode sharing GroupId (see PlaceConnectorNode) - deleting a
	// connector removes it everywhere it appeared, not just on the current floor. Returns false if
	// no node with that ConnectorGroupId exists.
	UFUNCTION(BlueprintCallable, Category = "Interior")
	bool DeleteConnectorGroup(const FString& GroupId);

	// Changes which floors an existing connector (GroupId) reaches to NewConnectsToFloors - a floor
	// newly added gets a fresh node created there (same position/type, same all-or-nothing
	// validation as PlaceConnectorNode - if any newly-added floor fails, nothing about the connector
	// changes), a floor dropped has its node removed, and every remaining node's ConnectsFloors is
	// updated to the new full list. Rejects an empty NewConnectsToFloors (use DeleteConnectorGroup
	// to remove a connector entirely instead). Returns false if no node with that ConnectorGroupId
	// exists, or the change was rejected.
	UFUNCTION(BlueprintCallable, Category = "Interior")
	bool SetConnectorFloors(const FString& GroupId, const TArray<int32>& NewConnectsToFloors);

	// A connector is one group of floors (GroupId) with a node on each floor it reaches. Each floor's node has its own position, orientation
	// and size: a lift is usually the same on every floor, stairs and escalators are not, and the person drawing it decides. Moving, rotating
	// and resizing take a floor (OnlyLevel) and change that floor's node alone, or 0 for every floor of the group.

	// Puts the floor nodes of connector GroupId at the positions in NewPositions (floor level -> position; floors not in it stay where they
	// are). All or nothing: every new spot is validated on its floor (building outline, walls, other connectors - see CanPlaceConnectorOnFloor)
	// and nothing moves unless all pass. Silent when it fails: called on every mouse move of a drag.
	bool SetConnectorPositions(const FString& GroupId, const TMap<int32, FVector2D>& NewPositions);

	// The position of every floor node of connector GroupId (floor level -> position); with OnlyLevel, just that floor's.
	TMap<int32, FVector2D> GetConnectorPositions(const FString& GroupId, int32 OnlyLevel = 0) const;

	// Rotates the floor node(s) of connector GroupId by DeltaDegrees about its own center (positive = counter-clockwise, same convention as
	// RotateRoom). Every node is validated on its floor and the rotation only applies if all of them pass; no partial rotation. Safe to call
	// every tick while a rotate key/button is held.
	UFUNCTION(BlueprintCallable, Category = "Interior")
	bool RotateConnectorGroup(const FString& GroupId, float DeltaDegrees, int32 OnlyLevel = 0);

	// Adjusts the SizeScale of the floor node(s) of connector GroupId by DeltaScale (clamped to [MinConnectorScale, MaxConnectorScale]); the same
	// all-must-pass validation as RotateConnectorGroup, and a discrete immediate step like GrowSelectedRoom/ShrinkSelectedRoom's NudgeSelectedRoomSize.
	UFUNCTION(BlueprintCallable, Category = "Interior")
	bool ScaleConnectorGroup(const FString& GroupId, float DeltaScale, int32 OnlyLevel = 0);

	// The rooms/walls spawned on a given floor - read-only, for a 2D floor plan renderer to draw
	// (see UInteriorFloorPlanWidget). Empty if that floor doesn't exist.
	UFUNCTION(BlueprintPure, Category = "Interior")
	const TArray<AInteriorRoom*>& GetRoomsOnFloor(int32 Level) const;
	UFUNCTION(BlueprintPure, Category = "Interior")
	AInteriorRoom* GetRoomById(const FString& RoomId) const;
	// ---- Undo / Redo ----

// Save the current interior state into the undo history.
	UFUNCTION(BlueprintCallable, Category = "Interior|History")
	void RecordHistorySnapshot();

	// Edits between BeginHistoryBatch and EndHistoryBatch make one Undo step instead of one each (deleting or retyping several rooms at once).
	// EndHistoryBatch(false) records nothing, for a batch in which nothing changed. Batches do not nest.
	void BeginHistoryBatch() { bBulkEditing = true; }
	void EndHistoryBatch(bool bChanged)
	{
		bBulkEditing = false;
		if (bChanged) RecordHistorySnapshot();
	}

	// Go back to the previous interior state.
	UFUNCTION(BlueprintCallable, Category = "Interior|History")
	bool Undo();

	// Go forward to the next interior state.
	UFUNCTION(BlueprintCallable, Category = "Interior|History")
	bool Redo();

	// Remove all stored undo/redo history.
	UFUNCTION(BlueprintCallable, Category = "Interior|History")
	void ClearHistory();
protected:
	virtual void BeginPlay() override;
	void HandleBuildingRemoved(const FString& BuildingId);

private:
	friend class FCompressedInteriorHistoryTest;
	// Builds a JSON object matching the "interior" schema (floors[].{wallHeight,wallThickness,
	// rooms[],navNodes[]}) from the currently loaded building's live state. Used by
	// SyncInteriorToBuildingGenerator.
	TSharedRef<FJsonObject> SerializeCurrentInterior() const;

	// Shared validation behind PlaceConnectorNode, SetConnectorFloors, RotateConnectorGroup, and
	// ScaleConnectorGroup: can a Type connector with this RotationDegrees/SizeScale sit at Position on
	// Level - the floor exists, and the connector's real 3D footprint (see
	// GetConnectorFootprintCorners, InteriorTypes.h - the same shape AInteriorConnectorMarker actually
	// builds, so this and the 3D preview never disagree) fits entirely inside the building's own
	// outline, doesn't come within half the wall thickness of any room/wall on that floor (being
	// inside a room's open interior is fine, only overlapping a wall itself is rejected), doesn't
	// overlap another connector's own footprint on that floor, and doesn't overlap a neighboring
	// building's own footprint. Logs the specific reason on failure.
	//
	// IgnoreGroupId skips nodes belonging to that ConnectorGroupId in the connector-vs-connector
	// check - needed by RotateConnectorGroup/ScaleConnectorGroup, which re-validate a connector's OWN
	// existing floor instances against everything else; without it, a connector would always overlap
	// itself and could never be rotated or scaled in place. Left empty (default) for a brand new
	// placement, which has no group of its own yet to exclude. bLogFailures false is for a caller that only asks (no log line for a "no").
	bool CanPlaceConnectorOnFloor(EInteriorNavNodeType Type, FVector2D Position, int32 Level, float RotationDegrees, float SizeScale, const FString& IgnoreGroupId = FString(), bool bLogFailures = true) const;

	// The reverse of CanPlaceConnectorOnFloor's wall-thickness check: would this room/wall
	// footprint's own walls end up inside a wall's solid thickness of an existing connector
	// (elevator/stairs/escalator) on Level - i.e. would creating/moving/resizing/rotating a room
	// to this footprint bury a connector inside a wall. Used by CreateRoomFromFootprint,
	// CommitRoomMove, ResizeRoom, and RotateRoom's commit step.
	bool DoesFootprintBlockConnector(const TArray<FVector2D>& Footprint, bool bClosedLoop, int32 Level) const;

	// Spawns Node's 3D preview placeholder marker (see AInteriorConnectorMarker) and assigns it to
	// Node.MarkerActor, then calls RebuildConnectorMarker to actually build it - called from every
	// site that does NavNodes.Add() (the JSON load path, PlaceConnectorNode, SetConnectorFloors).
	// No-op for PathNode (nothing to spawn) or if Building/Generator aren't available.
	void SpawnConnectorMarker(FInteriorNavNode& Node, APolyBuilding* Building);

	// Rebuilds Node.MarkerActor's mesh from Node's current Position/Level/RotationDegrees/SizeScale
	// and hides it if Node.Level isn't the currently active floor - called by SpawnConnectorMarker
	// right after spawning (initial build) and by RotateConnectorGroup/ScaleConnectorGroup (in-place
	// rebuild of an existing marker, no respawn). No-op if Node.MarkerActor is null.
	void RebuildConnectorMarker(FInteriorNavNode& Node, APolyBuilding* Building) const;

	// See ScaleConnectorGroup.
	static constexpr float MinConnectorScale = 0.5f;
	static constexpr float MaxConnectorScale = 2.0f;

	UPROPERTY()
	ABuildingGenerator* Generator;

	UPROPERTY()
	FString LoadedBuildingId;

	int32 ActiveFloor = 1;
	uint64 RoomSearchRevision = 0;
	uint64 NavigationRevision = 0;
	bool bLoadingInterior = false;
	void NotifyNavigationLayoutChanged();

	// Rooms spawned for the currently loaded building, keyed by floor level.
	UPROPERTY()
	TMap<int32, FInteriorRoomList> RoomsByFloor;

	// Elevator/stairs/escalator/path nodes for the currently loaded building. UPROPERTY() so the
	// struct's own MarkerActor UPROPERTY() (InteriorTypes.h) is actually reachable by GC reflection -
	// without it on this containing TArray, UHT has no path down into FInteriorNavNode at all (matches
	// RoomsByFloor's own UPROPERTY() right above, which this had drifted out of sync with).
	UPROPERTY()
	TArray<FInteriorNavNode> NavNodes;

	// Wall defaults per loaded floor, keyed by level - kept around after the JSON parse so
	// AddFloor has something sensible to inherit.
	TMap<int32, FInteriorFloorInfo> FloorInfoByLevel;

	TArray<FInteriorEntrance> Entrances;
	TArray<FInteriorEntrance> AllEntrances;

	// The loaded building's utility points, all floors (each has its Level).
	TArray<FInteriorUtility> Utilities;

	// The loaded building's reference images by floor.
	TMap<int32, FInteriorReferenceImage> ReferenceImages;

	// Room ids in use for the currently loaded building, for CreateRoomFromFootprint's uniqueness
	// check. Cleared whenever a different building is loaded.
	TSet<FString> UsedRoomIds;

	// See ConsumeConnectorFailure. Mutable: CanPlaceConnectorOnFloor is a const question that leaves its answer's reason here.
	mutable FString LastConnectorFailure;

	// ---- Undo / Redo History ----

	struct FInteriorHistorySnapshot
	{
		FHistorySnapshotText Json;
		int32 FloorCount = 1;
		int32 FirstLevel = 1;
		// An edit to another building is recorded on the transition into this snapshot.
		FString EntranceOwnerId;
		TSharedPtr<FJsonObject> RemovedEntrance;
		// The edit that made this snapshot changed only the reference pictures: Undo and Redo then put the pictures back and leave the rooms alone (rebuilding every
		// room of the building for a picture's size made them lag).
		bool bReferenceImagesOnly = false;
	};
	bool bRecordingReferenceImageEdit = false;
	// The reference picture of a floor object of an interior JSON; false when it has none or one that cannot be kept.
	static bool ReadReferenceImageOfFloor(const FJsonObject& FloorObject, FInteriorReferenceImage& Out);
	void RecordHistorySnapshotInternal(const FString& EntranceOwnerId, TSharedPtr<FJsonObject> RemovedEntrance);
	bool RestoreHistorySnapshot(int32 TargetIndex);
	TArray<FInteriorHistorySnapshot> InteriorHistory;

	int32 HistoryIndex = -1;

	bool bIsRestoringHistory = false;

	// While true, edits do not record undo snapshots (a bulk operation records one itself when it is done).
	bool bBulkEditing = false;
};
