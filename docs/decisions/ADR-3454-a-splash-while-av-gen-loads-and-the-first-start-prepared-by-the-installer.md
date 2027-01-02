# ADR-3454: A splash while AV Gen loads, and the first start prepared by the installer

Status: Accepted (2026-12-31)

## Context

The first start on a Mac took about a minute (57 to 76 s measured cold on an M2 Max, 0.5 to 0.9 s once cached). Almost
all of it is Metal compiling shaders. Metal keeps the result in the user's Darwin cache folder under the app's bundle
identifier; Dawn's own pipeline cache (ADR-1811) saves only about 3 s of it. The window showed "Compiling shaders..."
and a bar that counted pipelines, which jumps and stalls: a quarter of the pipelines had landed when 28% of the time had
passed, and one 20 s stretch landed none.

## Decision

**The installer prepares.** `avgen --prepare` creates a GPU device, builds the renderer once and exits. No window, no
settings or preferences folder, no audio, MIDI, network, assistant or keychain, and it is not counted as a start
(ADR-3418). `install.sh from-package app` starts it in the background and waits, for 20 s at most, until it has printed
its first line: on a Mac that has never run the app, macOS checks it at its first launch, and killed a background launch
("Malware rejection", syspolicyd) when the installer's script that started it had already been deleted. Nothing about
macOS's checks is changed. A preparation that fails, is killed or is missing never fails the installation; the first
start then does the work.

**One splash for every interactive start** (`platform/splash`, `app/startup`): the AV Gen lettering, a row of sound bars
that fill from the left, "Loading" and the version. It says "Finishing installation" only when this user's first start
really has that one-time preparation to do (`startup::splashWords`). It is the first thing a start does: before the video system it registers the program
as SDL itself does (`Cocoa_RegisterApp`, a function of the pinned SDL that is safe to call again). A start that was
prepared before shows it 0.4 s after the process started; once seen it stays at least 1 s; it stays until Studio, and a double-clicked project, have been drawn, with the
main window fully transparent and letting clicks through meanwhile. A start that fails says one plain sentence, with no file names or folders, and offers the
log (`~/Library/Logs/avgen/last-start.log`). Headless runs, renders, queues, the bridge, captures, scripts, profiles and
assistant runs have no splash. The "Compiling shaders" screen and title are gone.

**The bar is a share of expected time** (`core/startup_progress`): a measured curve of when each share of the pipelines
lands, followed by the clock and rescaled to how fast this Mac is. It never goes back and is full only when the window is
ready. Nothing in it knows what is being loaded.

**The words.** Text a person or an agent reads says "loading" instead of naming shader compilation. The custom shader
feature and developer documents keep their words.

## Measured

On an M2 Max that was busy with builds, with an unused bundle identifier and home: `--prepare` took 88 s; the run after
it took 3.6 s, and the one after that 0.8 s. Without preparing, the same cold run took 89 s. The preparation builds the
same set of pipelines Studio's start builds. In the virtual machine used for testing, about 18 s of shaders are built
again on every start, prepared or not, so its times say nothing about this.

Time from the process starting to the splash being up, in the virtual machine: 0.23 to 0.39 s on later starts; 2.28 s
on the first opening of a newly installed copy, of which 1.23 s passed before the program's first line (macOS loading
and checking it) and about 1 s registering it.

## Still to be shown

The installer route was proved with a stand-in: an unsigned probe package carrying the public signed and notarized AV Gen,
on fresh virtual machines. The real signed package built from this code must be tried on a fresh clone once it exists,
before anyone is told that it works.

## Not included

Preparing after an update has downloaded, before the restart: the first start after an update that changed shaders still
does the work, behind the splash, saying "Loading". If wanted later, the updater can run the new copy's `--prepare`.
