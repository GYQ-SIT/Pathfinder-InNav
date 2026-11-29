#pragma once

#include "CoreMinimal.h"
#include "Blueprint/UserWidget.h"
#include "MobileNavSource.h"
#include "MobilePreferences.h"
#include "MobileSearchHistory.h"
#include "MobileSavedPlaces.h"
#include "MobileSheetFlow.h"
#include "MobileLocationSource.h"
#include "MobileAppWidget.generated.h"

class UBorder;
class UButton;
class UCanvasPanel;
class UImage;
class UScaleBox;
class USizeBox;
class UTextBlock;
class UWidget;
class UWidgetSwitcher;
class UMobileSearchPageWidget;
class UMobileSearchOverlayWidget;
class UMobilePlacePageWidget;
class UMobileRoutePageWidget;
class UMobileNavigatePageWidget;
class UMobileMapWidget;
class UMobileGpsMarkerWidget;
class UMobileExplorePageWidget;
class UMobileSavedPageWidget;
class UMobileProfilePageWidget;
class UVerticalBox;
class UMobileArrivedPageWidget;

// Where the main pieces of the phone screen are, in design pixels (the phone screen is 375 wide however big the window is), so a test can
// check that nothing falls off a small or a tall screen.
struct FMobileLayoutSnapshot
{
	double DesignWidth = 0.0;
	double DesignHeight = 0.0;
	double SheetTop = 0.0;
	double SheetHeight = 0.0;
	double TabBarTop = 0.0;
	double TabBarHeight = 0.0;
	double HeaderBottom = 0.0;
	double TopBarBottom = 0.0;
	double ControlsBottom = 0.0;
	bool bControlsVisible = false;
};

// The phone app's screen: a full-screen map area with a draggable bottom sheet, a top bar, the level and locate controls, and four tabs
// at the bottom. Portrait only. Pages read navigation data through IMobileNavSource. The sheet's flow is FMobileSheetFlow.
//
// The layout is always 375 design pixels wide: the whole screen is scaled to the window's width, so a bigger or smaller phone looks the
// same, only taller or shorter. A window 375 pixels wide shows design pixels one to one.
UCLASS()
class INNAVI_API UMobileAppWidget : public UUserWidget
{
	GENERATED_BODY()

public:
	static constexpr double DesignWidth = 375.0;
	// As in the prototype: a header (the app's name) of 44 at the top of every tab, and a tab bar of 60 at the bottom. The status bar and the gesture bar
	// of a phone come on top of them (SafeTop, SafeBottom).
	static constexpr double HeaderHeight = 44.0;
	static constexpr double TabBarHeight = 60.0;
	// The sheet is at least this tall while walking (the instruction card, the progress and the button need about this; it is otherwise 26 percent of the screen,
	// which a short phone window does not give them).
	static constexpr double NavigationSheetHeight = 290.0;
	// The part of the sheet's top that drags it: the handle and a little around it.
	static constexpr double HandleZoneHeight = 28.0;
	// The map's search field (a tap opens the full-screen search): 46 tall, 12 below the header and 12 from each side. The top row (the title, Overview,
	// 2D / 3D) is 42 tall and comes under it, 76 below the header. The map's toolbar (level, locate, more) and its gap above the sheet. The toolbar and the
	// plan are hidden while the sheet is open to its top (88 percent), as in the prototype.
	static constexpr double SearchDockTop = 12.0;
	static constexpr double SearchDockHeight = 46.0;
	static constexpr double SearchDockMargin = 12.0;
	static constexpr double TopRowTop = 76.0;
	// The sheet open to its top stops this far under the top row (not over the search field), as in the prototype.
	static constexpr double TopRowGap = 18.0;
	static constexpr double TopRowHeight = 42.0;
	static constexpr double ControlsHeight = 42.0;
	static constexpr double ControlsGap = 12.0;

	enum class ETab : uint8 { Explore, Directory, Saved, Profile };

	// Lays the screen out for a window LocalWidth x LocalHeight (in Slate units). Called every frame from the window's real size; tests
	// call it with the sizes of several phones.
	void ApplyViewportSize(double LocalWidth, double LocalHeight);

	// The status bar and the gesture bar of a phone (design pixels). Zero on the desktop; set from the device when there is one.
	void SetSafeInsets(double Top, double Bottom);

	FMobileLayoutSnapshot GetLayoutSnapshot() const;

	const FMobileSheetFlow& GetFlow() const { return Flow; }
	EMobileSheetSnap GetSnap() const { return Snap; }
	ETab GetActiveTab() const { return ActiveTab; }
	bool IsShowing3D() const { return bShow3D; }

	void SetActiveTab(ETab Tab);
	// For trying the screen on the desktop: goes the way through the flow to a state (Search, Place, Route, Navigating, Arrived).
	void PreviewState(EMobileSheetState Target);
	// For trying the route page: opens one of its drop-downs (From, To, Building, Level).
	void PreviewOpenSelect(const FString& Name);
	void SendSheetEvent(EMobileSheetEvent Event);
	// A place was picked on the search page: the sheet moves on to it.
	void ShowPlace(const FMobilePlace& Place);
	// Makes a place the one the place page shows, without moving the sheet.
	void SelectPlace(const FMobilePlace& Place);
	// Finds the route again for the start, the destination and the ways between levels, and shows it on the route page.
	void RefreshRoute();
	// The person changed something on the route page (from, to, where My location is, the ways between levels): the screen keeps it and finds the route again.
	void ApplyRouteRequest(const FMobileRouteRequest& Changed);
	// Walking: the next instruction (on a real phone this follows the person; here a button), and the last one is the arrival.
	void AdvanceNavigation();
	void RefreshNavigation();
	void RefreshArrived();
	// Shows on the map what the sheet is about: the place, the route, the person walking; and keeps the level button right.
	void RefreshMap();
	// Tells the search page where the walk starts (a place the person chose, or nothing for My location).
	void RefreshSearchStart();
	void RefreshSaved();
	void ApplyMap();
	// The dot of the person on the map: the step they are at while walking, the place they start from, or My location (a guess, not drawn with a GPS fix).
	void UpdatePositionDot();
	void SetSnap(EMobileSheetSnap NewSnap);
	// The sheet's height right now, mid-drag or mid-move included (design pixels).
	double GetSheetHeight() const { return SheetHeight; }
	// Skips the sliding so the sheet is at its rest height at once (tests, and the first frame).
	void SnapSheetNow();

	// What a drag on the handle does; the mouse and touch events below both end up here. Positions are in design pixels from the top left.
	bool BeginSheetDrag(const FVector2D& DesignPosition);
	void MoveSheetDrag(const FVector2D& DesignPosition);
	void EndSheetDrag(const FVector2D& DesignPosition);
	bool IsDraggingSheet() const { return bDraggingSheet; }
	// What a press, a move and a release of one pointer do to the sheet (the mouse and touch events above call these). Only the pointer that
	// pressed on the handle moves it; a second one (the mouse cursor of an emulator click, which comes with the touch) is ignored.
	FReply HandlePointerDown(const FGeometry& Geometry, const FPointerEvent& Event);
	FReply HandlePointerMove(const FGeometry& Geometry, const FPointerEvent& Event);
	FReply HandlePointerUp(const FGeometry& Geometry, const FPointerEvent& Event);

	UWidget* FindNamedWidget(const FName& Name) const;
	bool AreTabsShown() const { return TabsShown(); }

	UMobileSearchPageWidget* GetSearchPage() const { return SearchPage; }
	UMobilePlacePageWidget* GetPlacePage() const { return PlacePage; }
	// Exit while walking asks first; these are the two answers. A walk that ends some other way (it arrives) closes the question.
	void ShowExitDialog();
	UFUNCTION()
	void ConfirmExit();
	UFUNCTION()
	void CancelExit();
	bool IsExitDialogOpen() const;
	// How many times a page was sent back to its top on opening (a test cannot scroll a page that has no layout, so it counts these).
	int32 GetPagesScrolledToTop() const { return PagesScrolledToTop; }
	// Whether the sheet is down at its lowest (the pages then show only a title and their button); not while walking.
	bool IsSheetMinimized() const;
	UMobileRoutePageWidget* GetRoutePage() const { return RoutePage; }
	UMobileNavigatePageWidget* GetNavigatePage() const { return NavigatePage; }
	UMobileMapWidget* GetMapView() const { return MapView; }
	// Where the phone's position comes from: the device's GPS on Android by default, a fake one in the tests (InNavi.Mobile.Gps).
	void SetLocationSource(TUniquePtr<IMobileLocationSource> InSource);
	// Reads the location about once a second and moves the blue dot. The tick calls it; the tests call it to step time without a frame.
	void UpdateLocation(float DeltaTime);
	UMobileExplorePageWidget* GetExplorePage() const { return ExplorePage; }
	UMobileSearchOverlayWidget* GetSearchOverlay() const { return SearchOverlay; }
	// The full-screen search: the map's (the buildings and places of the site) and the Explore tab's (the sites).
	void OpenMapSearch();
	void OpenExploreSearch();
	// What the search picked, shown as if it had been chosen from the list under the map, whatever the sheet was doing (a route is left): a place goes
	// to its page, a building to the map and the list of its places.
	void OpenSearchedPlace(const FMobilePlace& Place);
	// A room tapped on the map: its place opens, whatever the sheet was doing; a walk or an arrival ends the trip (a route only looked at keeps it, to add a stop).
	void OpenPlaceFromMap(const FMobilePlace& Place);
	// The map's room tap (the same code as the tap itself, so it can be tested).
	void HandleMapPlaceTapped(const FString& PlaceId);
	void OpenSearchedBuilding(const FString& BuildingId);
	// What was searched lately (the lists of the full-screen search). Kept in this file from now on, and read from it.
	const FMobileSearchHistory& GetSearchHistory() const { return SearchHistory; }
	void UseSearchHistoryFile(const FString& Path);
	const FString& GetSiteId() const { return SiteId; }
	// Opens a site (a card on Explore): everything starts again for it, on the map tab.
	void OpenSite(const FString& NewSiteId);
	const FString& GetMapBuildingId() const { return MapBuildingId; }
	int32 GetMapLevel() const { return MapLevel; }
	bool IsMapOverview() const { return bMapOverview; }
	// The level popup (the L1 button above the sheet): open or closed, and a choice in it.
	bool IsLevelPopupOpen() const { return bLevelPopupOpen; }
	void SetLevelPopupOpen(bool bOpen);
	void ChooseMapLevel(int32 Level);
	// The Overview, Locate and 2D / 3D buttons.
	void ToggleOverview();
	void LocateMe();
	void SetMap3D(bool bShow3DMap);
	// Zooms the map by a step (a pinch or the mouse wheel do the same); the view always moves by dragging, as in the prototype's second iteration.
	void ZoomMap(double Delta);
	// A tap on a building of the overview opens it.
	void OpenBuilding(const FString& BuildingId);
	UMobileArrivedPageWidget* GetArrivedPage() const { return ArrivedPage; }
	int32 GetNavStepIndex() const { return NavStepIndex; }
	const FMobileRoute& GetCurrentRoute() const { return CurrentRoute; }
	// Several destinations: the selected place is the first; these come after it. The route of each leg (the first from the start, each next one from the
	// destination before it) is planned one after the other; CurrentRoute is the first leg while the route page shows, and the leg being walked while walking.
	const TArray<FString>& GetStopPlaceIds() const { return StopPlaceIds; }
	const TArray<FMobileRoute>& GetLegs() const { return Legs; }
	int32 GetLegIndex() const { return LegIndex; }
	int32 GetDestinationCount() const { return SelectedPlace.Id.IsEmpty() ? 0 : 1 + StopPlaceIds.Num(); }
	// The destinations of the trip the route page last showed (the first, then the stops): what "Add stop" on the place page adds to.
	const TArray<FString>& GetTripDraft() const { return TripDraft; }
	// Whether the place page's button says Add stop (a trip is open and this place is not in it) instead of Get directions.
	bool CanAddStopFromPlace() const;
	// The place page's button: Get directions, or Add stop when a trip is open.
	void RequestDirections();
	const FMobileRoutePreferences& GetRoutePreferences() const { return RoutePreferences; }
	bool IsPlaceSaved(const FString& PlaceId) const { return SavedPlaces.Contains(PlaceId); }
	const FMobileSavedPlaces& GetSavedPlaces() const { return SavedPlaces; }
	UMobileSavedPageWidget* GetSavedPage() const { return SavedPage; }
	// Keeps the saved places in a file (the real app does; tests do not touch one unless they ask), and reads what is in it.
	void UseSavedFile(const FString& Path);
	// For trying the Saved tab: saves some places (comma separated ids) without a file.
	void PreviewSave(const FString& CommaIds);
	// A saved place was tapped: its site opens if it is another, and the place with it.
	void OpenSavedPlace(const FMobilePlace& Place);
	UMobileProfilePageWidget* GetProfilePage() const { return ProfilePage; }
	const FMobilePreferences& GetPreferences() const { return Preferences; }
	// Keeps the preferences in a file (as for the saved places) and reads what is in it.
	void UsePreferencesFile(const FString& Path);
	// The Profile tab's reset: no saved places, the app's own preferences.
	void ResetSavedAndPreferences();
	// The theme or the text size changed: every page is built again in the new look, and the screen is put back as it was (the same tab, site,
	// place, route and step). The Profile tab asks for it while one of its own buttons is being tapped, so it happens a moment later; tests call
	// it themselves.
	void RebuildForAppearance();
	bool IsAppearanceRebuildQueued() const { return bAppearanceRebuildQueued; }
	const FString& GetStartPlaceId() const { return StartPlaceId; }
	int32 GetMyLocationLevel() const { return MyLocationLevel; }
	const FString& GetMyLocationBuildingId() const { return MyLocationBuildingId; }
	const FMobilePlace& GetSelectedPlace() const { return SelectedPlace; }
	IMobileNavSource* GetSource() const { return Source.Get(); }
	// Inject a source before TakeWidget/AddToViewport (tests and alternative data providers).
	void SetSource(TSharedPtr<IMobileNavSource> InSource, const FString& InitialSite = FString());

protected:
	virtual TSharedRef<SWidget> RebuildWidget() override;
	virtual void NativeTick(const FGeometry& MyGeometry, float InDeltaTime) override;
	virtual void NativeDestruct() override;
	virtual FReply NativeOnMouseButtonDown(const FGeometry& InGeometry, const FPointerEvent& InMouseEvent) override;
	virtual FReply NativeOnMouseMove(const FGeometry& InGeometry, const FPointerEvent& InMouseEvent) override;
	virtual FReply NativeOnMouseButtonUp(const FGeometry& InGeometry, const FPointerEvent& InMouseEvent) override;
	virtual FReply NativeOnTouchStarted(const FGeometry& InGeometry, const FPointerEvent& InGestureEvent) override;
	virtual FReply NativeOnTouchMoved(const FGeometry& InGeometry, const FPointerEvent& InGestureEvent) override;
	virtual FReply NativeOnTouchEnded(const FGeometry& InGeometry, const FPointerEvent& InGestureEvent) override;

private:
	UFUNCTION()
	void OnTabExploreClicked();
	UFUNCTION()
	void OnTabDirectoryClicked();
	UFUNCTION()
	void OnTabSavedClicked();
	UFUNCTION()
	void OnTabProfileClicked();
	UFUNCTION()
	void OnOverviewClicked();
	UFUNCTION()
	void OnLevelClicked();
	void UpdateBarometer(float DeltaTime);
	UFUNCTION()
	void SetBarometerBaseline();
	UFUNCTION()
	void ConfirmBarometerFloor();
	UFUNCTION()
	void OnLocateClicked();
	// The compass appears once the map is turned (a twist of two fingers, or Shift and a drag with a mouse), turns with it, and a tap turns the map back.
	UFUNCTION()
	void OnCompassClicked();
	void UpdateCompass(double RotationRadians);
	UFUNCTION()
	void OnShow2DClicked();
	UFUNCTION()
	void OnShow3DClicked();
	UFUNCTION()
	void OnMapSearchClicked();
	// Leaves the walk or the route the sheet was on and goes back to "Where to?", so a search can start anything over.
	void ReturnToSearchState();

	// Turns the screen's position (Slate units, from the window's top left) into design pixels.
	FVector2D ToDesign(const FGeometry& Geometry, const FVector2D& ScreenSpacePosition) const;

	void RefreshTabs();
	// The tab bar is there on every tab, but on the map tab only while the sheet is the list of places (Where to?): the place, the route, the walk and the
	// arrival take its room, as in the prototype. The height of what is under the sheet: the bar (when it is there) and the gesture bar.
	bool TabsShown() const;
	double TabAreaHeight() const;
	void RefreshModeButtons();
	void RefreshSiteName();
	// On a phone: reads the safe area the system reports (a camera cut-out, the status and gesture bars) and lays the screen out inside it.
	void ApplyDeviceSafeArea();
	// Makes the look of the preferences the open one, and asks for the pages to be built again if they were built in another.
	void SyncAppearance();
	// The volume of the app's sounds: what the controller plays them at.
	void ApplyVolume(float Volume);
	void QueueAppearanceRebuild();
	void RefreshSheetPage();
	void PositionSheet();
	// Whether the level and locate buttons have room between the top bar and the sheet.
	bool ControlsFit() const;
	// Whether the sheet is open to the top (80 percent of the space between the header and the tab bar or more).
	bool SheetIsOpen() const;
	double RestHeight(EMobileSheetSnap Target) const;
	// The rest height (of the three) closest to a height the sheet was dragged to.
	EMobileSheetSnap NearestRestSnap(double Height) const;
	// Minimised: the sheet is down at its lowest (not while walking), so its pages show only a title and their button.
	void ApplyMinimized();

	UPROPERTY()
	UScaleBox* PhoneScaleBox = nullptr;
	UPROPERTY()
	USizeBox* PhoneSize = nullptr;
	UPROPERTY()
	UCanvasPanel* Phone = nullptr;
	UPROPERTY()
	UBorder* StorageError = nullptr;
	float StorageErrorSeconds = 0.f;
	void ShowStorageError();
	// "End this journey?": Exit asks before it ends the walk (the prototype does), and the walk goes on unless the person ends it.
	UPROPERTY()
	UBorder* ExitDialog = nullptr;
	EMobileSheetState LastSheetState = EMobileSheetState::Search;
	void ScrollPageToTop(UUserWidget* Page);
	int32 PagesScrolledToTop = 0;
	UPROPERTY()
	UBorder* SheetBorder = nullptr;
	UPROPERTY()
	UWidgetSwitcher* SheetPages = nullptr;
	UPROPERTY()
	UBorder* TabBarBorder = nullptr;
	UPROPERTY()
	UBorder* TopBarBorder = nullptr;
	UPROPERTY()
	UBorder* HeaderBorder = nullptr;
	UPROPERTY()
	UButton* OverviewButton = nullptr;
	UPROPERTY()
	UTextBlock* OverviewLabel = nullptr;
	UPROPERTY()
	UWidget* ControlsBox = nullptr;
	UPROPERTY()
	UButton* CompassButton = nullptr;
	UPROPERTY()
	UWidget* CompassPicture = nullptr;
	UPROPERTY()
	UBorder* ExploreOverlay = nullptr;
	UPROPERTY()
	UBorder* SavedOverlay = nullptr;
	UPROPERTY()
	UBorder* ProfileOverlay = nullptr;
	UPROPERTY()
	UButton* TabButtons[4] = { nullptr, nullptr, nullptr, nullptr };
	UPROPERTY()
	UTextBlock* TabLabels[4] = { nullptr, nullptr, nullptr, nullptr };
	UPROPERTY()
	UBorder* TabIcons[4] = { nullptr, nullptr, nullptr, nullptr };
	// The picture in each tab's icon, when the icon's texture is imported (else the icon is the square the border draws).
	UPROPERTY()
	UImage* TabPictures[4] = { nullptr, nullptr, nullptr, nullptr };
	UPROPERTY()
	UButton* Mode2DButton = nullptr;
	UPROPERTY()
	UButton* Mode3DButton = nullptr;
	UPROPERTY()
	UTextBlock* Mode2DLabel = nullptr;
	UPROPERTY()
	UTextBlock* Mode3DLabel = nullptr;
	// Where the places come from (the prototype's data for now), the site shown, and the place the person picked.
	TSharedPtr<IMobileNavSource> Source;
	FString SiteId;
	FMobilePlace SelectedPlace;
	UPROPERTY()
	UMobileSearchPageWidget* SearchPage = nullptr;
	UPROPERTY()
	UMobilePlacePageWidget* PlacePage = nullptr;
	UPROPERTY()
	UMobileRoutePageWidget* RoutePage = nullptr;
	UPROPERTY()
	UMobileNavigatePageWidget* NavigatePage = nullptr;
	UPROPERTY()
	UMobileMapWidget* MapView = nullptr;
	// The GPS dot, a layer above the map.
	UPROPERTY()
	UMobileGpsMarkerWidget* GpsMarker = nullptr;

	TUniquePtr<IMobileLocationSource> LocationSource;
	float LocationPollSeconds = 0.f;
	float HeadingPollSeconds = 0.f;
	bool bGpsHadFixForDot = false;
	TOptional<FVector2D> LastLocation;
	UPROPERTY()
	UMobileExplorePageWidget* ExplorePage = nullptr;
	// The full-screen search over the whole screen, and the search field of the map that opens it.
	UPROPERTY()
	UMobileSearchOverlayWidget* SearchOverlay = nullptr;
	UPROPERTY()
	UWidget* SearchDock = nullptr;
	UPROPERTY()
	UMobileSavedPageWidget* SavedPage = nullptr;
	UPROPERTY()
	UMobileProfilePageWidget* ProfilePage = nullptr;
	UPROPERTY()
	UTextBlock* SiteNameText = nullptr;
	UPROPERTY()
	UTextBlock* LevelLabel = nullptr;
	UPROPERTY()
	UTextBlock* BarometerLabel = nullptr;
	UPROPERTY()
	UButton* BarometerBaselineButton = nullptr;
	UPROPERTY()
	UButton* BarometerConfirmButton = nullptr;
	TOptional<int32> BarometerCandidate;
	int32 BarometerStableSamples = 0;
	double BarometerCandidateHeight = 0.0;

	TOptional<double> BarometerPressure;
	TOptional<double> BarometerBaseline;
	FString BarometerSite;
	FString BarometerBuilding;
	int32 BarometerLevel = 0;
	float BarometerPollSeconds = 0.f;
	UPROPERTY()
	UVerticalBox* LevelPopupList = nullptr;
	UPROPERTY()
	UBorder* LevelPopupBorder = nullptr;
	// What the map shows: a level of a building, or the overview of the site.
	FString MapBuildingId;
	int32 MapLevel = 1;
	bool bMapOverview = false;
	bool bLevelPopupOpen = false;
	// The label of the map (the building and level, or the site), at the bottom left above the sheet.
	UPROPERTY()
	UBorder* MapCaption = nullptr;
	// The edge of the level button, black while its list is open.
	UPROPERTY()
	UBorder* LevelFieldBorder = nullptr;
	UPROPERTY()
	UMobileArrivedPageWidget* ArrivedPage = nullptr;
	// Which step of the route the person is on while walking (0-based).
	int32 NavStepIndex = 0;
	FMobileRoute CurrentRoute;
	FMobileRouteRequest ActiveRouteRequest;
	TUniquePtr<IMobileRouteJob> PendingRoute;
	// The route graph being got ready in the background (IMobileNavSource::BeginWarmup), started a moment after the app is up so that the first route is quick.
	TUniquePtr<IMobileRouteJob> PendingWarmup;
	float WarmupDelay = 0.f;
	bool bWarmupStarted = false;
	// The sites whose graph is still to be got ready (the one on show was first), one at a time: a route can be asked for in any of them.
	TArray<FString> WarmupSites;
	// The trip: destinations after the first, the route of each leg planned so far, the leg being walked, the leg being planned, and the destinations of
	// the trip the route page last showed.
	TArray<FString> StopPlaceIds;
	TArray<FMobileRoute> Legs;
	int32 LegIndex = 0;
	int32 PendingLeg = 0;
	TArray<FString> TripDraft;
	// The selected place and the stops, in order.
	TArray<FString> DestinationIds() const;
	// Plans the leg that ends at destination Index, and (when that is found and there are more) the legs after it.
	void PlanLeg(int32 Index);
	void FinishLeg(int32 Index, const FMobileRoute& Result);
	void ForgetTrip();
	// Tells the place page whether its button is Add stop (a trip is open) or Get directions.
	void RefreshPlaceButton();
	// The app starts with the lift chosen, so that it is clear which way between levels the route takes (the others are a tap away).
	FMobileRoutePreferences RoutePreferences = FMobileRoutePreferences::LiftOnly();
	// Where "My location" is for the route (the prototype lets the person say which building and level they are on).
	FString MyLocationBuildingId;
	int32 MyLocationLevel = 1;
	// The places the person saved, and the one they chose to start from (empty = their location).
	FMobileSavedPlaces SavedPlaces;
	// What the person searched for lately (the full-screen search).
	FMobileSearchHistory SearchHistory;
	// How the person chose the app to look (the Profile tab).
	FMobilePreferences Preferences;
	// The look the pages were built in, and whether a build again is waiting.
	EMobileTheme BuiltTheme = EMobileTheme::Light;
	bool bBuiltLarger = false;
	bool bAppearanceRebuildQueued = false;
	FString StartPlaceId;

	FMobileSheetFlow Flow;
	ETab ActiveTab = ETab::Explore;
	EMobileSheetSnap Snap = EMobileSheetSnap::Half;
	bool bShow3D = false;

	double DesignHeight = 812.0;
	double Scale = 1.0;
	double SafeTop = 0.0;
	double SafeBottom = 0.0;
	float SafeAreaPollSeconds = 0.f;
	// A line in the log every two seconds with how long the frames took (not in a shipping build), to see how the app runs on a phone.
	int32 PerfFrames = 0;
	int32 PerfSlowFrames = 0;
	int32 PerfVerySlowFrames = 0;
	double PerfSeconds = 0.0;
	double PerfWorst = 0.0;
	double SheetHeight = 0.0;
	bool bDraggingSheet = false;
	bool bSheetMoved = false;
	// The pointer that started the drag (a finger, or the mouse). A phone can report both for one click (the emulator sends the touch and the
	// mouse cursor's moves), and only the one that pressed may move the sheet.
	int32 DragPointerIndex = INDEX_NONE;
	bool bDragIsTouch = false;
	double DragStartY = 0.0;
	double DragStartHeight = 0.0;
	bool bSheetSettled = false;
};
