#pragma once

#include "CoreMinimal.h"

// A planar polygon navigation mesh built from authored data, independent of rendered actors,
// collision and the currently selected floor. Detour searches its polygon corridor and funnels it.
class FNavigationNavMesh
{
public:
	struct FWall { FVector2D A, B; };
	static TSharedPtr<FNavigationNavMesh> Build(const TArray<FVector2D>& Boundary,
		const TArray<FWall>& Walls, const TArray<TArray<FVector2D>>& Exclusions, double Clearance, bool bSolidBoundary = true);
	static TSharedPtr<FNavigationNavMesh> Load(TArray<uint8> Data);
	// Successful clipping can leave no transit space. A null shared pointer means build failure.
	static TSharedPtr<FNavigationNavMesh> Empty();
	~FNavigationNavMesh();
	bool FindPath(FVector2D Start, FVector2D End, double SnapDistance, TArray<FVector2D>& Out) const;
	const TArray<uint8>& GetData() const { return Data; }
	int32 GetPolygonCount() const;

private:
	FNavigationNavMesh() = default;
	TArray<uint8> Data;
	class dtNavMesh* Mesh = nullptr;
};
