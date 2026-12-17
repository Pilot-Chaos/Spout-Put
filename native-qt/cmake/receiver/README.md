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
  `versus-lib`) in the component fragment when it is known; otherwise Task 10
  wires it after the component lands.
- Do not edit `native-qt/CMakeLists.txt` for a component; add or change your
  fragment instead.
