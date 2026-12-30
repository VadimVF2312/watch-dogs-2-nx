// Label Watch Dogs 2 JMPREL import slots in a Ghidra program.
//
// Usage (Ghidra headless post-script):
//   analyzeHeadless <project_dir> WD2 -import eboot.normalized.elf \
//       -processor x86:LE:64:default -cspec gcc \
//       -scriptPath tools/ghidra \
//       -postScript LabelImports.java <abs-path>/analysis/imports.csv
//
// The input ELF should be produced by tools/make_normalized_elf.py. The CSV is
// produced by tools/resolve_nids.py. This script only adds labels/comments to
// the user's local Ghidra project; it does not modify the game dump.
//
// @category WD2
// @author wd2-recomp

import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;

import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.address.AddressSpace;
import ghidra.program.model.listing.CodeUnit;
import ghidra.program.model.symbol.SourceType;

public class LabelImports extends GhidraScript {

    private static List<String> parseCsvLine(String line) {
        List<String> out = new ArrayList<>();
        StringBuilder cur = new StringBuilder();
        boolean inQuotes = false;
        for (int i = 0; i < line.length(); i++) {
            char c = line.charAt(i);
            if (inQuotes) {
                if (c == '"') {
                    if (i + 1 < line.length() && line.charAt(i + 1) == '"') {
                        cur.append('"');
                        i++;
                    } else {
                        inQuotes = false;
                    }
                } else {
                    cur.append(c);
                }
            } else if (c == '"') {
                inQuotes = true;
            } else if (c == ',') {
                out.add(cur.toString());
                cur.setLength(0);
            } else {
                cur.append(c);
            }
        }
        out.add(cur.toString());
        return out;
    }

    private static String sanitize(String s) {
        StringBuilder b = new StringBuilder();
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                (c >= '0' && c <= '9') || c == '_') {
                b.append(c);
            } else {
                b.append('_');
            }
        }
        if (b.length() == 0) {
            b.append("import");
        }
        if (Character.isDigit(b.charAt(0))) {
            b.insert(0, 'i');
        }
        if (b.length() > 80) {
            b.setLength(80);
        }
        return b.toString();
    }

    @Override
    public void run() throws Exception {
        String[] args = getScriptArgs();
        if (args.length < 1) {
            printerr("usage: LabelImports.java <path-to-analysis/imports.csv>");
            return;
        }
        File csv = new File(args[0]);
        if (!csv.isFile()) {
            printerr("imports CSV not found: " + csv.getAbsolutePath());
            return;
        }

        AddressSpace space = currentProgram.getAddressFactory().getDefaultAddressSpace();
        int tx = currentProgram.startTransaction("Label WD2 imports");
        boolean commit = false;
        int labeled = 0;
        int skipped = 0;
        int resolved = 0;
        try (BufferedReader br = new BufferedReader(
                new InputStreamReader(new FileInputStream(csv), StandardCharsets.UTF_8))) {
            String headerLine = br.readLine();
            if (headerLine == null) {
                printerr("empty imports CSV");
                return;
            }
            List<String> header = parseCsvLine(headerLine);
            int cSlot = header.indexOf("slot_va");
            int cNid = header.indexOf("nid");
            int cResolved = header.indexOf("resolved_name");
            int cLib = header.indexOf("import_lib_name");
            int cCategory = header.indexOf("category");
            int cFull = header.indexOf("full_name");
            if (cSlot < 0 || cNid < 0 || cFull < 0) {
                printerr("CSV missing expected columns (slot_va/nid/full_name)");
                return;
            }

            String line;
            while ((line = br.readLine()) != null) {
                if (line.trim().isEmpty()) {
                    continue;
                }
                List<String> row = parseCsvLine(line);
                if (row.size() <= Math.max(cSlot, Math.max(cNid, cFull))) {
                    skipped++;
                    continue;
                }
                long slotVa;
                try {
                    String s = row.get(cSlot).trim();
                    if (s.startsWith("0x") || s.startsWith("0X")) {
                        slotVa = Long.parseUnsignedLong(s.substring(2), 16);
                    } else {
                        slotVa = Long.parseLong(s);
                    }
                } catch (NumberFormatException e) {
                    skipped++;
                    continue;
                }
                String nid = row.get(cNid).trim();
                String resolvedName = (cResolved >= 0 && cResolved < row.size())
                        ? row.get(cResolved).trim() : "";
                String lib = (cLib >= 0 && cLib < row.size()) ? row.get(cLib).trim() : "?";
                String category = (cCategory >= 0 && cCategory < row.size())
                        ? row.get(cCategory).trim() : "?";
                String fullName = row.get(cFull).trim();
                String displayName = resolvedName.isEmpty() ? fullName : resolvedName;
                if (!resolvedName.isEmpty()) {
                    resolved++;
                }

                Address addr = space.getAddress(slotVa);
                String labelText = "wd2_imp_" + sanitize(displayName) + "_" + sanitize(nid);
                getSymbolTable().createLabel(addr, labelText, SourceType.IMPORTED);
                String comment = "WD2 import slot: " + displayName + "  [" + lib + "/" + category +
                        "]  NID " + nid + "  encoded=" + fullName;
                getListing().setComment(addr, CodeUnit.PLATE_COMMENT, comment);
                labeled++;
            }
            commit = true;
        } finally {
            currentProgram.endTransaction(tx, commit);
        }
        println("LabelImports: labeled=" + labeled + " resolved=" + resolved + " skipped=" + skipped);
    }
}
