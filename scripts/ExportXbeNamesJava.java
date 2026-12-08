// Export Xbox XBE analysis from Ghidra (Java replacement for ExportXbeNames.py on Ghidra 12.2+).
// @category XboxRecomp

import java.io.BufferedWriter;
import java.io.File;
import java.io.FileOutputStream;
import java.io.OutputStreamWriter;
import java.nio.charset.StandardCharsets;

import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Function;
import ghidra.program.model.listing.FunctionIterator;
import ghidra.program.model.listing.FunctionManager;
import ghidra.program.model.symbol.Namespace;
import ghidra.program.model.symbol.Symbol;
import ghidra.program.model.symbol.SymbolIterator;
import ghidra.program.model.symbol.SymbolTable;

public class ExportXbeNamesJava extends GhidraScript {

	private static String hexAddr(Address addr) {
		try {
			return String.format("0x%08X", addr.getOffset());
		} catch (Exception e) {
			return String.valueOf(addr);
		}
	}

	private static String getNamespaceStr(Namespace ns) {
		try {
			if (ns == null) {
				return "";
			}
			String name = ns.getName(true);
			if (name == null || "Global".equals(name)) {
				return "";
			}
			return name;
		} catch (Exception e) {
			return "";
		}
	}

	private static String jsonStr(String s) {
		if (s == null) {
			return "\"\"";
		}
		StringBuilder sb = new StringBuilder(s.length() + 2);
		sb.append('"');
		for (int i = 0; i < s.length(); i++) {
			char c = s.charAt(i);
			switch (c) {
			case '"': sb.append("\\\""); break;
			case '\\': sb.append("\\\\"); break;
			case '\b': sb.append("\\b"); break;
			case '\f': sb.append("\\f"); break;
			case '\n': sb.append("\\n"); break;
			case '\r': sb.append("\\r"); break;
			case '\t': sb.append("\\t"); break;
			default:
				if (c < 0x20) {
					sb.append(String.format("\\u%04x", (int) c));
				} else {
					sb.append(c);
				}
			}
		}
		sb.append('"');
		return sb.toString();
	}

	private int exportFunctions(File outDir) throws Exception {
		FunctionManager fm = currentProgram.getFunctionManager();
		FunctionIterator funcs = fm.getFunctions(true);
		File outFile = new File(outDir, "functions.json");
		int count = 0;
		try (BufferedWriter w = new BufferedWriter(
				new OutputStreamWriter(new FileOutputStream(outFile), StandardCharsets.UTF_8))) {
			w.write("[\n");
			boolean first = true;
			while (funcs.hasNext()) {
				Function f = funcs.next();
				String sig = "";
				try {
					sig = f.getPrototypeString(false, false);
				} catch (Exception e) {
					try {
						sig = f.getSignature().getPrototypeString();
					} catch (Exception e2) {
						sig = "";
					}
				}
				String cc = "";
				try {
					cc = f.getCallingConventionName();
					if (cc == null) cc = "";
				} catch (Exception e) {
					cc = "";
				}
				int pcount = -1;
				try {
					pcount = f.getParameterCount();
				} catch (Exception e) {
					pcount = -1;
				}
				if (!first) {
					w.write(",\n");
				}
				first = false;
				w.write(" {\n");
				w.write("  \"address\": " + jsonStr(hexAddr(f.getEntryPoint())) + ",\n");
				w.write("  \"name\": " + jsonStr(f.getName()) + ",\n");
				w.write("  \"signature\": " + jsonStr(sig) + ",\n");
				w.write("  \"calling_convention\": " + jsonStr(cc) + ",\n");
				w.write("  \"param_count\": " + pcount + ",\n");
				w.write("  \"is_thunk\": " + (f.isThunk() ? "true" : "false") + ",\n");
				w.write("  \"namespace\": " + jsonStr(getNamespaceStr(f.getParentNamespace())) + "\n");
				w.write(" }");
				count++;
			}
			w.write("\n]\n");
		}
		println("Exported " + count + " functions -> " + outFile.getAbsolutePath());
		return count;
	}

	private int exportSymbols(File outDir) throws Exception {
		SymbolTable st = currentProgram.getSymbolTable();
		SymbolIterator it = st.getAllSymbols(true);
		File outFile = new File(outDir, "symbols.json");
		int count = 0;
		try (BufferedWriter w = new BufferedWriter(
				new OutputStreamWriter(new FileOutputStream(outFile), StandardCharsets.UTF_8))) {
			w.write("[\n");
			boolean first = true;
			while (it.hasNext()) {
				Symbol sym = it.next();
				Address addr = sym.getAddress();
				if (addr == null) continue;
				if (!first) {
					w.write(",\n");
				}
				first = false;
				w.write(" {\n");
				w.write("  \"address\": " + jsonStr(hexAddr(addr)) + ",\n");
				w.write("  \"name\": " + jsonStr(sym.getName()) + ",\n");
				w.write("  \"type\": " + jsonStr(String.valueOf(sym.getSymbolType())) + ",\n");
				w.write("  \"namespace\": " + jsonStr(getNamespaceStr(sym.getParentNamespace())) + ",\n");
				w.write("  \"source\": " + jsonStr(String.valueOf(sym.getSource())) + ",\n");
				w.write("  \"primary\": " + (sym.isPrimary() ? "true" : "false") + "\n");
				w.write(" }");
				count++;
			}
			w.write("\n]\n");
		}
		println("Exported " + count + " symbols -> " + outFile.getAbsolutePath());
		return count;
	}

	@Override
	protected void run() throws Exception {
		String[] args = getScriptArgs();
		File outDir = new File(args.length > 0 && !args[0].isEmpty() ? args[0] : "ghidra_export");
		outDir.mkdirs();
		println("=== ExportXbeNamesJava ===");
		exportFunctions(outDir);
		exportSymbols(outDir);
	}
}
