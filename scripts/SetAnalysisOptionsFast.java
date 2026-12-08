// Fast pre-analysis options for Ghidra headless CRT/XDK Function ID naming.
// Disables slow decompiler parameter/switch analyzers not needed by merge_names.py.
// @category XboxRecomp

import java.util.Map;
import ghidra.app.script.GhidraScript;

public class SetAnalysisOptionsFast extends GhidraScript {

	private void setBool(Map<String, String> opts, String name, boolean val) {
		if (opts.containsKey(name)) {
			setAnalysisOption(currentProgram, name, val ? "true" : "false");
			println("[pre] " + name + " = " + val);
		}
	}

	@Override
	protected void run() throws Exception {
		Map<String, String> opts = getCurrentAnalysisOptionsAndValues(currentProgram);
		setBool(opts, "Function ID", true);
		setBool(opts, "Library Identification", true);
		setBool(opts, "Demangler Microsoft", true);
		setBool(opts, "Windows x86 PE RTTI Analyzer", true);
		setBool(opts, "RTTI Analyzer", true);
		setBool(opts, "Windows x86 PE Exception Handling", true);

		// Slow decompiler analyzers are not needed for Function ID naming.
		setBool(opts, "Decompiler Parameter ID", false);
		setBool(opts, "Decompiler Switch Analysis", false);

		setBool(opts, "Scalar Operand References", true);
		setBool(opts, "Aggressive Instruction Finder", true);
		setBool(opts, "Reference", true);
		setBool(opts, "Shared Return Calls", true);
		println("[pre] fast analysis option setup complete.");
	}
}
