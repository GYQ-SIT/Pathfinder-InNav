# Pathfinder — Indoor Navigation System Application

Team **Pathfinder** · Project **InNavi** · CSD3401 / UXG3400 (Fall 2026)

A standalone Unreal Engine application that adds an interior layer to the
school's 3D model: select a building (the campus itself loads from a SQL-backed
database), enter or import interior data (JSON), generate a schematic interior
in 3D, and navigate — inside a building, across floors, between buildings and
across the open ground between them. It also has an Android phone app (a test
build, reading project data and routes through a mobile data adapter).

## The problem

Knowing which building a room is in is not enough to find it. In a large building such as
SIT Punggol's E2/3 (ten floors, more than 200 rooms), students and visitors can lose time
searching floor by floor, especially on a first visit.

## Who it is for

| User group | Example user | What they need |
|---|---|---|
| New students (phone app) | Alex, in the first week of term, has a class at Project Hub - Prototyping (E2-04-01) and has never been inside E2/3 | Find the room and know which lift or stairs to take |
| Visitors (phone app) | A guest invited to an event who does not know the campus | Find the building and then the room, without an account |
| Map maintainers (editor) | The person who keeps a building's floor plans up to date | Change rooms, doors and lifts, and check that rooms can be reached, without writing code |

## What it gives them

- **Less searching:** search for a room and see the route before setting off, with the floor changes, the distance and the estimated time.
- **A route that suits the person:** turn lifts, escalators or stairs on or off, for example to avoid stairs.
- **No account or server:** the map ships with the app, so searching and routing work without an internet connection.
- **Easier upkeep:** one editor draws the interior, and its validator reports rooms that cannot be reached.

## What makes it different

One project file made in our own editor drives a phone app that guides a person from the campus
map to a specific room across floors, with no indoor positioning hardware and no server.

## Repository layout

- `README.md` — this file
- `.gitignore` — UnrealEngine template, plus signing keys, packaging output and personal test files
- `.github/workflows/` — CI: `build-windows.yml` (builds the editor from a clean checkout of `main`, runs the MSVC static analysis and every
  automation test, on a self-hosted Windows runner), `lint.yml` (JSON, secrets, configuration, headers and document links; GitHub-hosted), `release-windows.yml` (a pushed tag builds the Windows
  package and publishes it as a release),
  `validate-json.yml` (checks JSON under `InNavi/Data` on a GitHub-hosted runner), `deploy-wiki.yml` (publishes `docs/`)
- `scripts/` — `lint.py` (the repository checks of `lint.yml`), `check-analysis.ps1` and `check-test-report.ps1` (turn the analysis log and
  the test report into a pass or a fail), `package-windows.ps1`, `smoke-test-package.ps1` and `publish-release.ps1` (the release build,
  see Releases below), `install-layout-validator.mjs` (installs the plugin package)
- `InNavi/` — the Unreal Engine project (open `InNavi/InNavi.uproject`)
  - `Source/InNavi/` — all the C++. The phone app is the files starting with `Mobile`
  - `Data/` — sample data, audio, default dock layouts
- `docs/`
  - `proposal.md` — project proposal
  - `architecture.md` — system architecture on one page: the five layers, one route search, and the questions for the code owners
  - `architecture-details.md` — the long version: the boundaries, the tech stack, every safeguard, the delivery pipeline, who owns what
  - `configuration.md` — every setting (files, flags, CI), where it is set, and where the secrets are kept
  - `performance.md` — the performance budgets and the measured numbers
  - `toolchain-decision.md` — stack/platform decisions and why
  - `deliverables.md` — ownership + M1/M2/M3 targets
  - `design/`
    - `project-file-format.md` — the project file: every field, units, versions, what happens to wrong input (and `docs/schemas/`, its JSON Schemas)
    - `interior-editor-guide.md` — **how to use the editor** (both screens: controls, panels, doors, floor generator, 3D, navigation)
    - `ui-panels-guide.md` — how the dock panels work and how to add one
    - `mobile-app-data-interface.md` — the phone app's screens and the data interface they use
  - `mobile-real-data-guide.md` — **how to connect the phone app to real data** (read this before working on it)
  - `android-install.md` — installing the phone app's test build on an Android phone
  - `android-signing.md` — building and signing the APK
  - `test-data/` — a project file for trying doors and campus routes (three buildings, A and B next to each other, C far away; the tests use it too)
  - `planning/` — Feature Plan + Technical Deliverable Plan

## Prerequisites

- Unreal Engine 5.8
- Visual Studio 2022 with the "Game development with C++" workload
- Git
- For the phone app only: the Android SDK/NDK that Unreal's Turnkey installs (see `docs/android-signing.md`)

## Getting started

```bash
git clone https://github.com/GYQ-SIT/Pathfinder-InNav.git
cd Pathfinder-InNav
```

1. Right-click `InNavi/InNavi.uproject` → **Generate Visual Studio project files** (first
   time only, or after pulling a change that adds/removes a C++ class).
2. Open the generated `.sln` in Visual Studio and build (or just double-click the
   `.uproject` to open directly in the Unreal Editor, which will offer to build for you).
   Close the editor before building from outside it: Unreal cannot build while it is open.
3. Hit **Play** in the Editor. Sample data lives under `InNavi/Data/`: the campus/
   exterior layer loads from `map_extended.db` (SQL-backed), and interior building
   layouts save/load as JSON (e.g. `E2_Filled.json`, the real ten-floor E2/3). For several buildings with doors
   and generated floors, **File > Load** `docs/test-data/entrance-test-2-with-doors.json`.

The editor has a full on-screen UI on both its screens (the campus and a building's
interior) — a dockable layout of Toolbar / Floor / Properties / Layers / Navigation /
Audio / Map / Debug panels, a top menu bar (File, Window), a 2D/3D preview toggle with its
own View/Edit sub-mode, and a Navigation panel that picks Start and Destination (a room, a
building's main door, or a click on the floor plan or the ground) and finds the route.
See `docs/design/interior-editor-guide.md` for the full control list and workflow.

**Window > Validation** opens the read-only layout validator on either screen. It checks
data, geometry, doors, connectors and room reachability, with clickable findings and JSON
report export. Findings never block editing or saving. See
[`docs/design/layout-validator.md`](docs/design/layout-validator.md) for usage and headless file validation.
The reusable plugin is versioned and distributed through GitHub Packages. See its
[package README](InNavi/Plugins/InNaviLayoutValidator/README.md) for exact-version installation,
and the [M2 evidence](docs/design/layout-validator-m2-compliance.md) for the D1–D5 mapping.

## Running the tests

About 390 automation tests (`InNavi.*`), including the measurements of `InNavi.Performance` (see
[`docs/performance.md`](docs/performance.md) for the budgets and the numbers). With the editor closed:

```bash
UnrealEditor-Cmd.exe InNavi/InNavi.uproject -ExecCmds="Automation RunTests InNavi; Quit" -unattended -nullrhi -nosplash
```

(`UnrealEditor-Cmd.exe` is in `Engine/Binaries/Win64` of the Unreal install.) Most tests open `docs/test-data/e2-test-fixture.json` (buildings E1, E2 and E6 with generated floors): it is a test
file, the app never loads it, so edit it only to change what the tests check. A part can be run on its own, e.g. `InNavi.Mobile` or
`InNavi.Navigation`. The Windows CI job runs **all** of them on every push to `main` and fails when one fails (the editor exits 0 either way, so
`scripts/check-test-report.ps1` reads the report); a pull request gets the hosted lint and JSON checks only, so run the tests (and the
static analysis, see below) on your own machine before opening one. Before a pull request, `python scripts/lint.py` runs the repository checks of `lint.yml`
on your own machine. The report and the performance measurements of every CI run are kept with it as a downloadable artifact.

The static analysis is the editor build with the MSVC analyser, then a check of its log (the editor closed):

```bash
Build.bat InNaviEditor Win64 Development -Project="<repo>\InNavi\InNavi.uproject" -WaitMutex -DisableAdaptiveUnity -StaticAnalyzer=Default -StaticAnalyzerOutputType=Text > analysis.log
powershell -File scripts\check-analysis.ps1 -Log analysis.log
```

(`Build.bat` is in `Engine/Build/BatchFiles` of the Unreal install.) It fails on a finding in the product code; findings in the test files are listed but do not count.

## Releases

A Windows build is published from a tag, not by hand. Tag a commit of `main` that passed CI and push the tag:

```bash
git tag m2-build-1
git push origin m2-build-1
```

`release-windows.yml` then packages the build on the Windows runner (`scripts/package-windows.ps1`: cook, stage, pak, clean, zip), starts
the package once without a window to see that it opens and closes (`scripts/smoke-test-package.ps1`), and attaches
`InNavi-<tag>.zip` to a GitHub release marked as a test build (`scripts/publish-release.ps1`). Tags look like `m<milestone>-build-<n>`.
The zip holds `InNavi.exe`, the campus database, the projects `E2_Filled.json` and `SIT.json`, the default layouts, `SampleProjects/` to try File > Load with, and `BUILD-INFO.txt`
(tag, commit, date). The same package can be made on your own machine with
`powershell -File scripts\package-windows.ps1 -Name InNavi-test -OutputDir C:\Temp\release` (editor closed). The Android phone app is
built and signed separately (`docs/android-signing.md`).

## Working agreement

The backlog is the Jira project **PAT** (<https://digipen-team-pathfinder.atlassian.net/jira/software/projects/PAT/list>): every piece of work is a story under an
epic with an owner, and the epics of the four technical deliverables are named in `docs/deliverables.md`. So that anyone can follow who did what:

- **Branch** from `main`, named for what it is (`YQ_nav_panel`), and open a **pull request** that **someone other than you reviews and approves** (step by step: [`docs/pull-request-guide.md`](docs/pull-request-guide.md)); the lint and JSON checks have to be green before it is merged, and you run the tests and the static analysis yourself first (the Windows build, analysis and tests run on `main` after the merge).
- **Name the Jira issue** in the pull request (the template asks for it) and start each commit message with its key when there is one: `PAT-123 Short summary`.
- **One owner per story**; a pull request that closes a story says so, and the story is moved to Done when it is merged.
- Do not commit personal files (your own edits of a project file, saved layouts); `lint.py` also fails on keys and addresses in the source.

## Performance budget

Navigation now defaults to polygon NavMesh routing through Detour, with the legacy visibility graph available using `innavi.NavigationBackend 0` (`1` selects NavMesh). Both the editor and phone adapter use the same backend. The [2026-12-09 comparison](docs/performance.md#navmesh-migration-comparison-2026-12-09) records cold/warm timing, routing data size and reachability for both.

Rooms also have a separate **Through travel** setting: by default, Corridor, Lift lobby and Study area permit transit, while other closed rooms remain reachable as starts/destinations without becoming shortcuts. Per-room overrides are saved as optional `allowTransit` booleans. Private/key-only access remains blocked. See the [editor guide](docs/design/interior-editor-guide.md) and [verification](docs/performance.md#room-transit-rule-verification-2026-12-09).

Desktop 60 FPS or more, phone 30 FPS or more; the campus loads in under 3 s, an interior opens in under 0.5 s, a route between buildings
takes under 1 s (p95). [`docs/performance.md`](docs/performance.md) records the machines, the new backend comparison and the historical measurements
(the legacy planner took about 0.9 s to build the ten-floor building's graph, then about 20 ms for later routes). The Debug panel (Window > Debug) shows
the frame rate while you use the app: the average, the 1 % low and the slowest frame of the last ten seconds.

## The phone app

An Android app (portrait) with Explore, Directory (map, search, route, walking, arrival), Saved and Profile tabs, built to the design
team's prototype. New builds use **real project data and routes** through `IMobileNavSource`; `-MobileMock` keeps the prototype available. Data selection, Android packaging and testing are described in
`docs/mobile-real-data-guide.md`. To try it on the desktop, in a phone-sized window:

```bash
UnrealEditor.exe InNavi/InNavi.uproject -game -windowed -ResX=375 -ResY=812 -MobileApp
```

To try it on a phone, install the test build from the repository's **Releases** page by following `docs/android-install.md`.

## Known limitations

- **No indoor positioning.** GPS cannot tell which floor you are on, so you choose it. A route can start from the GPS position only inside a campus building or within 8 m of one.
- **Steps do not advance by themselves.** While navigating, you tap **Next instruction**.
- **One full interior.** In the SIT campus project only E2/3 has rooms; the other buildings are outlines.
- **Not checked on site.** Distances, times and directions have not been verified by walking them.
- **Outdoor routes** are straight-line paths around buildings; they do not follow roads or footpaths.
- **Phone screens compared with the design prototype:** no "Up next" list or "Show my current level" while walking, the route is one colour, and there are no room-type icons (see `docs/design/ui-gap-list.md`).
- **Utility points** cannot be searched for, and routes do not pass through them.
- **A new map for the phone needs a new build,** because the project files are packaged inside the app.
- **Platforms:** the editor runs on Windows and the phone app on Android 8 or newer (64-bit ARM). There is no iPhone version, and the AR mode in the proposal is not built.

## Supported platforms

The editor and the desktop app: **Windows 11 only**, in practice — this is a UE5 project built and packaged on
Windows; the team's Linux VM has no Windows toolchain to compile it (see the CI/CD note in `docs/deliverables.md`), and macOS has
not been set up or tested. The phone app: **Android 8 or newer, 64-bit ARM** (and an x86_64 build for PC emulators); there is no iPhone version.

## Documentation (the team wiki)

The documents of `docs/` are published as the team wiki, a MkDocs site rebuilt by `deploy-wiki.yml` on every push to `main` that changes
them: **http://51.79.240.111:5000/** (the team12 VM of the course). The
wiki and this repository say the same thing: `docs/` is the one source, and the wiki is only how it is read. Start with `architecture.md`.

## Team

Who owns which component is in `docs/architecture-details.md` (section 8) and `docs/deliverables.md`.
