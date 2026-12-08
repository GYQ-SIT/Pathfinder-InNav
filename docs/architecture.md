# System architecture

> Team **Pathfinder** · Project **InNavi** · v2.0, 2026-11-18. One page and two diagrams, written for T1 (PAT-169) by reading the code as
> someone who did not write it. The long version (every safeguard and delivery step) is [architecture-details.md](architecture-details.md).

## What InNavi is

InNavi shows the way **inside and between buildings**. An administrator draws or generates the buildings and their floors in a **Windows
editor**; students and visitors use the same data in an **Android phone app** that finds a route from where they are to a room. Both are one
Unreal Engine 5.8 program written in C++; there is no server, and everything is read from files.

## The five layers

```mermaid
flowchart TB
    subgraph Clients["Who uses it"]
        Editor["<b>Editor</b> (Windows)<br/>start screen, campus screen,<br/>interior editor, dock panels"]
        Phone["<b>Phone app</b> (Android)<br/>explore, search, route, navigate"]
    end
    subgraph Logic["What it knows how to do"]
        Interior["<b>Interior generation</b><br/>rooms, doors, lifts and stairs,<br/>floors, undo, floor generator"]
        Routing["<b>Routing</b><br/>graph of the walkable space,<br/>shortest path, instructions"]
    end
    subgraph Data["What it keeps"]
        Project["<b>Data</b><br/>project files (JSON),<br/>campus database (SQLite)"]
        Validator["Layout validator<br/>(plugin)"]
    end
    Editor --> Interior
    Editor --> Routing
    Editor --> Project
    Phone --> Routing
    Phone --> Project
    Interior --> Project
    Routing --> Interior
    Routing --> Project
    Validator --> Project
    Editor --> Validator
```

An arrow means **uses**. The folder `InNavi/Source/InNavi/` is flat, so the layers are groups of files, not folders.

| Layer | What it is for | Main code |
|-------|----------------|-----------|
| **Editor** | The screens an administrator works in: choose a project, pick a building on the campus, edit its floors on a 2D plan or in 3D, plan a route. One controller holds the session (what is open, selected, unsaved). | `NavPlayerController`, `EditScreenWidget`, `InteriorScreenWidget`, dock system, `NavigationPanelWidget` |
| **Phone app** | The visitor's screens. They talk to a data source through one interface, so the same screens run on real project data or on the design team's prototype data. | `Mobile*Widget`, `IMobileNavSource` with `FMobileRealSource` and `FMobileMockSource` |
| **Data** | A project is a JSON file: buildings with outlines, floors, rooms, doors and lifts. The campus outlines come from a SQLite file made from OpenStreetMap. Saving, loading and the campus model live here. | `BuildingGenerator`, `ProjectFile`, `ProjectLibrary`, `Data/*.json`, `Data/map_extended.db` |
| **Interior generation** | Turns floors from the data into rooms, walls, doors and lifts that can be edited, checked and undone; can also fill an empty floor with a believable layout in one click. | `InteriorGenerator`, `InteriorRoom`, `FloorLayout`, `PolyBuilding` (the building shell) |
| **Routing** | Builds polygon navigation meshes from authored floor plans and outdoor building outlines. Detour A* finds paths within each surface; a small connector graph joins floors and buildings. The visibility-graph/Dijkstra backend remains selectable for comparison. | `NavigationNavMesh`, `NavigationRoutePlanner`, `NavigationInstructions`, `NavigationRouteVisualization` |

The **layout validator** is a separate plugin (`InNaviLayoutValidator`) that checks a project file for mistakes (overlapping rooms, doors that
point at a room that is not there). It works on plain data, so it needs nothing of the editor.

## One route search

```mermaid
flowchart LR
    Pick["1. Pick Start and Destination<br/>(Navigation panel, or the phone's Route page)"] --> Job["2. A route job starts<br/>(spread over frames,<br/>can be cancelled)"]
    Job --> Read["3. Read: copy every building's<br/>floors, rooms, doors, lifts<br/>and entrances"]
    Read --> Graph["4. Build or load polygon meshes<br/>for floors and outdoor space;<br/>join authored entrances,<br/>lifts and stairs"]
    Graph --> Solve["5. Detour A* within surfaces;<br/>Dijkstra over the small<br/>connector graph"]
    Solve --> Result["6. Route points"]
    Result --> Words["Instructions<br/>(turn left, take the lift ...)"]
    Result --> Draw["Drawing<br/>(2D plan, 3D)"]
    Result --> Steps["Phone steps"]
```

- The job works on **copies** of the data, so editing while it runs cannot crash it; if the project changes under it, the search stops with a message.
- Meshes and connector paths are **cached** in memory and versioned files; geometry, doors, lifts, entrances, scale and the selected backend determine the cache key.
- Navigation meshes use authored data rather than preview collision. Switching the displayed floor does not remove navigation surfaces, and the phone's routing world does not need Unreal's world navigation system. These meshes are planar per floor; the migration does not add surveyed ramps or indoor positioning.
- `innavi.NavigationBackend 1` selects NavMesh (the default); `innavi.NavigationBackend 0` selects the legacy visibility graph and Dijkstra. Each job captures its backend when it starts. See [the comparison measurements](performance.md#navmesh-migration-comparison-2026-12-09).
- The editor and the phone use the **same planner and the same wording** (`NavigationInstructions`), so a route reads the same on both.
- Room transit is separate from access in both backends. Automatic Corridor, Lift lobby and Study area rooms allow through travel; other closed rooms permit only arrival/departure. The room's optional `allowTransit` boolean overrides this default without overriding private/key-only access. Transit meshes exclude endpoint-only rooms; query-local room legs attach actual starts/destinations through doors. Dijkstra enforces the same rule on visibility edges. See the [room-transit verification](performance.md#room-transit-rule-verification-2026-12-09).
- Floors are numbered by **level**: 1 is the ground floor, 2, 3 ... go up, B1 is -1, and there is no level 0. A building may start on any level
  (a walkway on the third floor) or go below ground.

## Things that are true everywhere

- **Everything is data.** The campus and every floor are rebuilt from files when a project opens; there is no hand-made 3D model of the campus.
- **One unit rule.** Positions in the files are footprint units; times the project's scale they are centimetres in the world.
- **Edits go through `InteriorGenerator`.** Routing, validation and the phone only read. Every edit bumps a revision number, which is how old
  routes and reports are noticed and thrown away.
- **The phone has its own routing worlds.** Browsing another site on the phone never changes what is open in the editor.

## Where to read more

[architecture-details.md](architecture-details.md) (safeguards, delivery, who owns what) · [design/project-file-format.md](design/project-file-format.md)
(the JSON) · [design/interior-editor-guide.md](design/interior-editor-guide.md) (the editor) · [design/layout-validator.md](design/layout-validator.md)
· [performance.md](performance.md) · [toolchain-decision.md](toolchain-decision.md) (why these tools).

## Questions for the code owners

Things I could not answer from the code or the documents. They are for the people who wrote the parts; answers go here, then the question is removed.

1. **Campus database.** Who makes `Data/map_extended.db` from OpenStreetMap, with which script and settings? The script is not in this repository, so nobody can rebuild the file today.
2. **Two sources of truth for interiors.** `InteriorGenerator` holds one building's live interior while `BuildingGenerator` keeps the others as JSON. Which one wins when they disagree, and which bugs have this caused?
3. **Why the phone builds its own routing worlds** instead of reusing the editor's. Is it only to keep the editor's open building untouched, or also for speed?
4. **The first route is the slow one.** The graph is joined pair by pair and grows roughly with the square of its points. What is the biggest building or campus we promise to support, and is a spatial grid planned before M3?
5. **`NavPlayerController` is about 6,000 lines.** Which of its jobs (tools, selection, camera, audio, project file state, inspection) is meant to move out first?
6. **Buildings from the database have 5 floors, and the buildings around them are 9 m boxes.** Where do these defaults come from, and should a building without authored floors show a floor count at all?
7. **Is the plugin meant to be used outside InNavi?** The page says it works on plain data, but it still expects InNavi's project format. Who is the second user?
8. **Who owns the dock system and the shared panels** after the editor screens settle? The ownership table in the detailed page lists one person for the whole UI layer.
