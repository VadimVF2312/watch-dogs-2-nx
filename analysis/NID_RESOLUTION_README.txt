NID resolution (WD2 CUSA04295 v01.18)

The eboot.elf import symbols are encoded SCE NIDs (example: zlfEH8FmyUA#6#5).
The module names were decoded from PT_SCE_DYNLIBDATA, but function names require a NID database.

Inputs generated here:
- symbols_nid.json / symbols_nid.csv        : 811 unique symbol NIDs used by eboot
- jmprel_import_slots.json / .csv           : 790 PLT/JMPREL import slots (slot VA -> NID)
- sce_tables.json                           : module/import tables decoded from SCE dynamic
- nid_db_template.json                      : template to fill with resolved names

How to resolve:
1. Obtain an open PS4 NID-to-name mapping (community dataset). Do NOT use proprietary SDKs.
2. Create a CSV with columns: nid,name,module (nid is the 11-char token before '#', e.g. zlfEH8FmyUA).
3. Run: python tools/resolve_nids.py --db nid_db_template.json --map your_nids.csv --out analysis/nid_db_resolved.json

This keeps the workflow reproducible and legal (no SDK).
