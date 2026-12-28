# ADR-3361: No program defines its own typeinfo for a standard exception

## Context

`gpu/resource_stats.cpp` was built with `-fno-rtti`, because it subclasses a class of the prebuilt Dawn, which has no
RTTI (ADR-1091). A file built that way emits private copies of the typeinfo of the standard exceptions its headers can
throw (`std::exception`, `logic_error`, `length_error`, `bad_alloc`, `bad_array_new_length`), and the linker used
those copies for the whole program. In `avgen`, `catch (const std::exception&)` then missed everything the C++ library
throws itself: a `runtime_error` fell through to `catch (...)`, and an `invalid_argument` with no such fallback ended
the process (`avgen --lab-case rendering:abc` aborted). The unit tests did not link that file, so none of them saw it.

## Decision

The subclass of the Dawn class is alone in `gpu/dawn_memory_dump.cpp`, the only file built with `-fno-rtti`. It holds
nothing that can throw and passes each row to a plain function. After linking `avgen`, `avgen_tests` and
`avgen_render_tests`, `tools/ci/check_std_typeinfo.sh` fails the build if the program defines the typeinfo of a
standard exception.

## Consequences

Errors the library throws are caught where the code says they are, with their message. A file that must be built
without RTTI has to stay as small as this one, and the check says when it does not.
