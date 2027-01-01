# Berry origin

This directory contains the portable Berry runtime and host generators carried
by Tasmota development commit
`37fed605bade755234b04e1076afbc31a7699eef` (Berry `1.1.0`).

Imported paths:

- `lib/libesp32/berry/src/`
- `lib/libesp32/berry/default/berry_conf.h`
- `lib/libesp32/berry/berry_port/`
- `lib/libesp32/berry/tools/coc/`
- `lib/libesp32/berry/LICENSE`

Tasmota application modules, examples, tests, executables, and generated
headers are deliberately excluded. Generated constant objects belong below
`build/work/<environment>/generated/berry/`.

Newmota carries these small integration changes:

- `NEWMOTA` selects Tasmota's compact embedded runtime configuration while
  leaving the Tasmota-only aligned allocator and desktop debug/solidify defaults
  disabled. The core configuration wrapper defines that integration identity;
  `default/newmota_conf.h` records the effective values for both the C compiler
  and Berry's intentionally simple COC macro scanner.
- generated-header includes use the configured include path instead of a
  source-tree-relative `generate/` directory.
- `be_bytecode.c` includes `<limits.h>` so its `LONG_MAX` test for 64-bit
  `long` integers does not depend on a transitive SDK include.
- `be_exec.c` and its Python port restore the instruction pointer and close the
  upvalues of abandoned frames after a failed protected call, so a native
  function such as `load()` can return to its Berry caller.
- the compiler (`be_code` and `be_parser`, C and Python port) and the bug fixes in
  `be_func`, `be_gc` and `be_strlib` (Python port: `be_func`, `be_lexer`,
  `be_oslib` and `be_strlib`) are taken from the later Tasmota commit
  `48b2cb947ac614ed36953576e1cde49f8cdda748`. Its `tojson()` support in
  `json.dump()` is a new feature and not included.
- the compiler gets seven fixes that Tasmota lacks, in the C and Python versions of
  `be_code`, `be_parser`, `be_decoder` and `be_exec`: `code_move()` redirects the
  result of the previous instruction only when it is in a temporary register, not
  in a local variable; jump targets are tracked per function instead of per
  block; `:=` and the end of a statement release all temporary registers; the
  integer literal -131072, which `LDINT` cannot encode, becomes a constant;
  `package_suffix()` keeps the key of a nested index in a reserved register;
  `a && b = 1` and `a || b := 1` are syntax errors instead of an endless loop;
  a block left by `break`, `continue` or an exception closes its captured variables.
- the memory fixes for berry-lang issue 563 in `be_byteslib`, `be_listlib` and `be_map` (C and
  Python port) are taken from the later Tasmota commit
  `36cd65e564d74fc2015ca4cc0358bac7aa7c7c8e`, with its regression tests in
  `src/app/services/berry/tests/`. In addition, two reserves no longer
  fail when only they exceed the size limit: the headroom of the `bytes()` constructor is cut to
  the limit, and `bytes.add()` reserves up to the limit and raises only when its value does not fit.

The C runtime, Python port, configuration, and generators must be updated from
one recorded Tasmota revision as a unit.
