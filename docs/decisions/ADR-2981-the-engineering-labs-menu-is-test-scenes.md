# ADR-2981: The Engineering Labs menu is called Test Scenes

Status: accepted

## Context

File's "Engineering Labs" menu opens a lab's fixture scene with its overlay profile. The name is the programme's, not the person's: what the menu offers is scenes to test with.

## Decision

The menu reads "Test Scenes". The labs, their registry and `docs/engineering-labs.md` keep their names (they are the engineering programme); only the menu a person sees, the Help page that lists the menus, and the one log line that repeated the menu path changed. Code comments that describe the menu say "Engineering Labs" where they mean the suite.
