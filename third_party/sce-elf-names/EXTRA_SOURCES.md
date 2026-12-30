# Provenance of `extra_verified.txt`

`extra_verified.txt` contains candidate identifiers only. Every line is kept
only if hashing it with the public Orbis NID algorithm produces one of the
import NIDs in Watch Dogs 2 (CUSA04295 v01.18). A guessed identifier that is
not a real export of the libraries used by this executable can therefore
never appear in the resolved table.

Candidate sources:

- **Fios2 API names** — public PS4 Fios2 API headers/reimplementations,
  including `sonny-tel/libSceFios2` (MIT, `sceFios2.h`), plus conventional
  `sceFios*` variants constructed for this project. Only identifiers that
  matched this eboot's NIDs are retained; no implementation code is copied.
- **C/POSIX/math/wchar names** — standard identifiers harvested from open
  system headers installed locally (devkitPro MSYS2), plus common prefixed
  variants (`_`, `__`, `posix_`). Only hash-verified matches are retained.

The main `sce.txt` / `libc.txt` files in this directory come from
`pedrocluis/sce-elf` (MIT OR Apache-2.0) at the commit recorded in `SOURCE.txt`.
