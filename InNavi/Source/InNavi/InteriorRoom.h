// Fill out your copyright notice in the Description page of Project Settings.

#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Actor.h"
#include "InteriorTypes.h"
#include "InteriorRoom.generated.h"

class UProceduralMeshComponent;
class UMaterialInstanceDynamic;

UCLASS()
class INNAVI_API AInteriorRoom : public AActor
{
	GENERATED_BODY()

public:
	AInteriorRoom();
	virtual void BeginDestroy() override;

	// Builds this room's walls: one wall-segment box per footprint edge (not a continuous offset
	// ring - simpler, and avoids self-intersection issues that polygon offsetting has on concave
	// room shapes), each split into pieces around any openings on that edge. Footprint/Scale/Offset
	// use the same "pre-scale units x Scale" convention as PolyBuilding. FloorBaseZ positions this
	// floor's walls vertically relative to the building's ground level, e.g.
	// (Level - 1) * building's exterior FloorHeight, so floors stack correctly.
	// bClosedLoop: true wraps the last point back to the first (a closed room, N points -> N walls -
	// the normal case); false stops after the last segment (a standalone open wall/partition line,
	// N points -> N-1 walls, no closing edge). Footprint needs at least 3 points when closed, 2 when
	// open.
	// Preview-only callers can skip collision cooking; editable rooms keep it enabled by default.
	void BuildWalls(const TArray<FVector2D>& Footprint, float Scale, FVector2D Offset, float FloorBaseZ, float WallHeight, float WallThickness, const TArray<FInteriorOpening>& Openings, bool bClosedLoop, bool bCreateCollision = true);

	// Repositions this room vertically and regenerates the mesh - used when removing a floor
	// shifts every floor above it down by one level. Footprint/openings/etc. are unchanged, only
	// FloorBaseZ moves.
	void SetFloorBaseZ(float NewFloorBaseZ);

	// Rebuilds the mesh with a new footprint. Size edits can reposition openings at their existing
	// widths; if they cannot fit, the room stays as it was and the call returns false.
	bool ResizeFootprint(const TArray<FVector2D>& NewFootprint, bool bFitOpenings = false);

	// Adds a single opening (e.g. from the "add door" tool - see AInteriorGenerator::AddDoorToRoom)
	// to whatever openings this room already has, and regenerates the mesh. Unlike BuildWalls, this
	// doesn't replace the footprint or any other cached input, just appends one more opening.
	void AddOpening(const FInteriorOpening& Opening);

	// Removes a single opening by id (e.g. from selecting a door and deleting it independently of
	// its room - see AInteriorGenerator::DeleteDoor) and regenerates the mesh, so the wall goes back
	// to solid there. No-op if no opening with that id exists.
	void RemoveOpening(const FString& OpeningId);

	// Slides a single opening (by id) to a new Offset along the same edge it's already on (e.g.
	// from dragging a door - see AInteriorGenerator::MoveDoor) and regenerates the mesh. No-op if no
	// opening with that id exists.
	void MoveOpening(const FString& OpeningId, float NewOffsetWorldUnits);

	// Sets a single opening's ConnectsTo field (see AInteriorGenerator::SetDoorConnectsTo) - a data-
	// only change, no mesh rebuild needed since it doesn't affect geometry. No-op if no opening with
	// that id exists.
	void SetOpeningConnectsTo(const FString& OpeningId, const FString& NewConnectsTo);

	UPROPERTY()
	FString RoomId;

	// Separate from the human-readable editor ID, which can be reused after deletion.
	FString NavigationId;

	UPROPERTY()
	FString RoomName;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Room")
	TArray<FString> RoomTags;

	// What kind of room this is - one value from RoomTypes::All(), unlike the free-form tags.
	UPROPERTY()
	FString RoomType = TEXT("Other");

	UPROPERTY()
	int32 FloorLevel = 1;

	// Access control, set by the "Create Room" step in the editor (public/private, key required).
	// Navigation blocks private/key-only rooms independently of their through-travel permission.
	UPROPERTY()
	bool bIsPublic = true;

	UPROPERTY()
	bool bRequiresKey = false;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Room")
	ERoomTransitPolicy TransitPolicy = ERoomTransitPolicy::Automatic;

	// The footprint/openings as originally given to BuildWalls - what serializing this room back
	// to JSON (see InteriorGenerator::SerializeCurrentInterior) reads from, so a saved-then-reloaded
	// room round-trips exactly.
	const TArray<FVector2D>& GetFootprint() const { return CachedFootprint; }
	const TArray<FInteriorOpening>& GetOpenings() const { return CachedOpenings; }
	bool IsClosedLoop() const { return CachedClosedLoop; }

	// Tints the walls and floor slab to a light green (3D Edit mode's selection indicator, the
	// equivalent of the 2D floor plan's red outline) when true, back to this room's own normal tint
	// when false. Mirrors APolyBuilding::SetHighlighted.
	void SetHighlighted(bool bHighlighted);

	// The floor slab shows the room's type colour (RoomTypes.h) while this is on, a plain grey when off. A freestanding wall has no floor.
	void SetTypeColourShown(bool bShown);

	// Re-reads RoomType, for when it changed after the room was built.
	void RefreshFloorTint();

	// The colour the floor slab has now: highlighted green, else the type colour or grey.
	FLinearColor GetFloorTint() const { return FloorColour(); }

private:
	// Regenerates the mesh from the cached inputs below. Called by both BuildWalls and
	// SetFloorBaseZ.
	void RebuildMesh();

	TArray<FVector2D> CachedFootprint;
	float CachedScale = 1.f;
	FVector2D CachedOffset = FVector2D::ZeroVector;
	float CachedFloorBaseZ = 0.f;
	float CachedWallHeight = 280.f;
	float CachedWallThickness = 20.f;

	// Z-fighting: two walls on the same line (a room's wall on the building's outer wall, two rooms that share a wall) have faces in the very same plane,
	// and the GPU cannot tell which is in front, so they flicker. Each room's walls are therefore a hair thicker and taller than the plain size, by a
	// step that differs from every neighbour's (see ChooseWallBiasLevel); the outer wall has level 0, a room never does.
	// The steps are in centimetres: 0.4 more on each side and 0.8 taller per level, and there are WallBiasLevels of them.
public:
	static constexpr int32 WallBiasLevels = 6;
	static constexpr float WallBiasThicknessStep = 0.4f;
	static constexpr float WallBiasHeightStep = 0.8f;
	int32 GetWallBiasLevel() const { return WallBiasLevel; }
	// The full route overview shows the room see-through (Opacity 0..1, the walls and the floor) so the route is seen inside it; a negative
	// Opacity gives the solid look back.
	void SetOverviewOpacity(float Opacity);
	// The plan area the walls cover, in world units (the room's footprint grown by the wall thickness); empty before the walls are built.
	const FBox2D& GetWallBounds() const { return WallBounds; }
private:
	// 1..WallBiasLevels: the lowest level that none of the rooms beside this one on the same floor has. 0 until the walls are built.
	int32 WallBiasLevel = 0;
	FBox2D WallBounds = FBox2D(ForceInit);
	int32 ChooseWallBiasLevel() const;
	TArray<FInteriorOpening> CachedOpenings;
	bool CachedClosedLoop = true;
	bool bGenerateCollision = true;

	UPROPERTY()
	UProceduralMeshComponent* MeshComp;

	UPROPERTY()
	UMaterialInstanceDynamic* DynMaterial;

	UPROPERTY()
	UMaterialInstanceDynamic* OverviewMaterial = nullptr;

	// Separate material for the floor slab (section 1, see RebuildMesh) - a distinct, plain tint
	// from the walls' own DynMaterial rather than sharing it, so the floor and walls read as
	// different surfaces once the 3D preview mode can actually see both at once.
	UPROPERTY()
	UMaterialInstanceDynamic* FloorDynMaterial;

	bool bTypeColourShown = true;
	bool bHighlightedNow = false;
	FLinearColor FloorColour() const;
};
