# Receiver component build fragments

`native-qt/CMakeLists.txt` globs `cmake/receiver/*.cmake` with
`CONFIGURE_DEPENDS` at the end and includes every fragment. Adding a fragment
re-runs CMake automatically; do not edit the shared `CMakeLists.txt`.

Each file is optional. A component task owns exactly one file and its own
sources/tests, so parallel tasks never edit the shared `CMakeLists.txt`.

Rules:

- Define the component library/executable and its `add_test` here. Link
  `versus-receiver-protocol`, `Qt6::Test` or the component's system libraries as
  the component needs; do not duplicate sources already in `versus-lib`.
- Use `versus_set_qt_test_environment(<test>)` for Qt tests so the runtime PATH
  is correct.
- Keep product integration (linking the component into `spout-put-receiver` or
  `versus-lib`) in the component fragment when it is known; otherwise a later
  integration step wires it after the component lands.
- Do not edit `native-qt/CMakeLists.txt` for a component; add or change your
  fragment instead.
- Fragments are included in **alphabetical file-name order** (`file(GLOB)` sorts,
  and the loop includes in that order). A fragment that consumes another
  component's target must therefore sort after it: `worker.cmake` is last for
  exactly this reason, because it links the targets owned by `audio.cmake`,
  `av1.cmake`, `decoder.cmake`, `opus.cmake`, `sbs_shader.cmake`,
  `spout_sender.cmake` and `viewer.cmake`. A new fragment that defines a target another fragment links
  must respect that ordering, or guard with `if(TARGET ...)`.
- A fragment may skip itself (`return()`) when its precondition is missing. A
  consumer must not assume the target exists: linking a skipped name makes CMake
  hand the linker a raw `versus-....lib` path and fail with a file-not-found far
  from the cause. `worker.cmake` checks every component target it links and skips
  the worker with a message naming the missing one.