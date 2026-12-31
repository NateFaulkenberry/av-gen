# ADR-3443: Every value is one tree, opened in place

Status: accepted
Date: 2026-12-31

## The report

> the buttons are small and lack padding, it doesnt need to say post before every option. the key value button looks
> weird, there's no grouping, no organization, i hate that i have to click "show more" to keep revealing stuff - i also
> kinda liked before how our old params panel was more an exapandable collapsable list. for example, I could exapdn env
> and see the params in there, but not have to click a button to go back to now find things under root

## What was wrong

Browsing the values of a project was a list of groups, each a button to a page of its own with a Back button. A page was a
flat list in the order the engine registered its values, a page of 40 at a time, and stopped at 120. Its rows carried the
path's first words because nothing above them did. Reset and the key mark were 13 pt marks at the end of a row whose
columns moved with its label.

## What it is now

**One tree.** `edit::ParamTree` arranges every exposed value once, when the scene's structure changes, from one answer
(`parameter.search {names: true}`: every path and label, no page). Groups inside groups follow the paths. The first level
has names and an order a person works in: the camera, the picture, the world, what is in it, what moves it. Names somebody
wrote (an object, a light, a character) stay as written. A group of one value is that value in the group above.

**In place.** A heading opens where it stands. There is no page, no Back, no "show more" and no limit, because only the
lines in view are drawn, and only their values are read.

**Said once.** A row's label leaves out what its headings say. The path is in the tooltip and in the row's menu.

**One name.** A value a section names better than the engine does (`edit::curatedName`: the environment's, a light's, an
object's) has that name in the tree and the pickers too, whole enough to stand alone: "Fog height falloff", "Wind speed". An
effect's values carry their schema's labels as parameters, so they are the same everywhere. A search finds a value by any
name it is shown under, the engine's own word for it and its path. The film's camera is "Main camera", the cameras somebody
placed are "Other cameras".

**The switch is in the heading.** A group's `enabled` is a box on its heading's line, and off it dims the group's rows.

**One set of columns** for every row and heading at any depth: label, control, reset, key. When the panel is too narrow
for them the control goes under the label.

**The key mark is a diamond**: filled when there is a key at the playhead, outlined in the accent colour when the value has
keys elsewhere, a plain outline when it has none. `parameter.get` says `keyAtPlayhead`.

**A search filters the same tree**, opened on its matches, and what is opened or closed during it is forgotten with it.

**With something selected** its own sections come first, and "All values" is the last heading, so nothing has to be
deselected to reach the rest.

## Where the open state lives

In the layout file (`editor-layout.ini`), beside the dock arrangement. It is how one person arranged their panels, not part
of a project: it must not make a project dirty, travel with it, or differ between two projects open one after the other.
An object's headings are kept for objects in general, so "Wind" stays open from one object to the next.

## Elsewhere

The MIDI panel's destination list and the Modulation panel's new route choose from the same tree (`ui::ParamPicker`), where
the first had a tree of its own and the second one flat list of every path. An open parent in the Outline shows all its
children; the list was already drawn only where it is in view.
