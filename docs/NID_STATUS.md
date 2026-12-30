# NID resolution status (Watch Dogs 2 CUSA04295 v01.18)

Generated from `analysis/nid_resolution_summary.json` after running
`tools/resolve_nids.py` against `third_party/sce-elf-names/` (pinned
`pedrocluis/sce-elf` MIT/Apache-2.0 wordlists + local hash-verified extras).

## Totals

| Metric | Count |
|---|---:|
| SCE symbols in dynsym | 813 |
| Unique NIDs | 811 |
| Unique NIDs resolved | 709 / 811 (87.4%) |
| JMPREL import slots | 790 |
| JMPREL slots with resolved human name | 706 / 790 (89.4%) |
| Unresolved unique JMPREL NIDs | 84 |
| Hash collisions | 0 |

The `#<base64 library index>#<link token>` suffix decoding maps 811/813
symbols to an import library (the two remaining symbols are non-import
entries with no suffix). Every JMPREL symbol resolves to a library and
category even when its human name is unknown.

## By import library (JMPREL slots)

| Import library | Resolved / slots | Coverage |
|---|---:|---:|
| libc | 169 / 180 | 93.9% |
| libkernel | 104 / 104 | 100% |
| libSceGnmDriver | 81 / 81 | 100% |
| libSceNpToolkit | 0 / 68 | 0% |
| libScePosix | 40 / 41 | 97.6% |
| libSceNet | 37 / 37 | 100% |
| libSceHttp | 28 / 28 | 100% |
| libSceFios2 | 24 / 24 | 100% |
| libSceNpManager | 16 / 16 | 100% |
| libSceNpUtility | 12 / 12 | 100% |
| libSceAjm | 10 / 10 | 100% |
| libSceUlt | 10 / 10 | 100% |
| libSceSsl | 10 / 10 | 100% |
| libScePlayGo | 10 / 10 | 100% |
| libSceNpWebApi | 9 / 9 | 100% |
| libSceNpParty | 8 / 8 | 100% |
| libScePad | 7 / 7 | 100% |
| libSceVideoOut | 7 / 7 | 100% |
| libSceNpCommerce | 7 / 7 | 100% |
| libSceFiber | 6 / 7 | 85.7% |
| libSceAudioOut | 7 / 7 | 100% |
| libSceSystemService | 6 / 6 | 100% |
| libSceUserService | 6 / 6 | 100% |
| libSceNetCtl | 6 / 6 | 100% |
| libSceInvitationDialog | 6 / 6 | 100% |
| libSceSaveData | 6 / 6 | 100% |
| libSceSaveDataDialog | 6 / 6 | 100% |
| libSceMsgDialog | 6 / 6 | 100% |
| libSceNpProfileDialog | 6 / 6 | 100% |
| libSceWebBrowserDialog | 6 / 6 | 100% |
| libSceAppContent | 6 / 6 | 100% |
| libSceJpegDec | 5 / 5 | 100% |
| libScePngDec | 5 / 5 | 100% |
| libSceNpAuth | 5 / 5 | 100% |
| libSceErrorDialog | 5 / 5 | 100% |
| libSceNpSignaling | 5 / 5 | 100% |
| libSceJpegEnc | 4 / 4 | 100% |
| libScePngEnc | 4 / 4 | 100% |
| libSceAudioIn | 4 / 4 | 100% |
| libSceShareUtility | 0 / 3 | 0% |
| libSceSysmodule | 2 / 2 | 100% |
| libSceRemoteplay | 2 / 2 | 100% |
| libSceNpCommon | 1 / 1 | 100% |
| libSceCommonDialog | 1 / 1 | 100% |
| libSceRandom | 1 / 1 | 100% |

## By category

| Category | Resolved / slots | Coverage |
|---|---:|---:|
| libc (libc + libScePosix) | 209 / 221 | 94.6% |
| network_np | 150 / 218 | 68.8% |
| kernel | 104 / 104 | 100% |
| graphics | 88 / 88 | 100% |
| misc | 39 / 43 | 90.7% |
| filesystem | 24 / 24 | 100% |
| ui_dialog | 24 / 24 | 100% |
| audio | 21 / 21 | 100% |
| content | 16 / 16 | 100% |
| system | 12 / 12 | 100% |
| save | 12 / 12 | 100% |
| input | 7 / 7 | 100% |

## Planned handling of unresolved groups

- **libSceNpToolkit (68)** — online services; planned offline stubs/error
  returns until the boot trace proves a concrete required symbol.
- **libc (11)** — need further verified name candidates. Unresolved imports
  still dispatch and log with NID, library and category.
- **libSceShareUtility (3), libSceFiber (1),
  libScePosix (1)** — small gaps; identify by call trace when they are hit.

## Files

- `analysis/nid_map.json` — resolved `nid -> name` map + metadata.
- `analysis/nid_db_resolved.json` — all symbols with library/category/name.
- `analysis/nid_resolution_summary.json` — full coverage + missing entries.
- `analysis/imports.csv` — enriched JMPREL slots for Ghidra/tools.
- `analysis/unknown_nids.txt` — 84 unresolved unique JMPREL NIDs.
- `runtime/src/wd2_nid_names_generated.c` — generated C lookup table.

## Re-run

```powershell
$py = "py"
& $py -3 tools\resolve_nids.py --analysis analysis --wordlists third_party\sce-elf-names
& $py -3 tools\export_recomp_inputs.py
```
