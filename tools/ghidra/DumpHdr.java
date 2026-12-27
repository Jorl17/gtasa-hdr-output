// Decompiles the functions of ProperShaders.asi that refer to the HDR post chain, SimulateHDR and presenting, with
// the strings each refers to, for planning an HDR output.
import ghidra.app.script.GhidraScript;
import ghidra.app.decompiler.*;
import ghidra.program.model.listing.*;
import ghidra.program.model.symbol.*;
import java.util.*;
public class DumpHdr extends GhidraScript {
    public void run() throws Exception {
        String[] parts = {"SimulateHDR", "Post effects run in HDR", "HDR post-fx", "quantis", "dither", "Present",
                          "bloom chain", "g_txSource", "Tonemap", "FirstBlock", "SecondBlock", "FP16", "A16B16G16R16F",
                          "PS_IsRenderingPostFX", "HUD", "Hud", "Direct3DCreate9Ex"};
        DecompInterface dec = new DecompInterface(); dec.openProgram(currentProgram);
        Map<Function, Set<String>> hits = new LinkedHashMap<>();
        for (Data d : currentProgram.getListing().getDefinedData(true)) {
            if (!d.hasStringValue()) continue;
            String s = String.valueOf(d.getValue());
            boolean want = false;
            for (String p : parts) if (s.contains(p)) { want = true; break; }
            if (!want || s.length() > 200) continue;
            for (Reference r : getReferencesTo(d.getAddress())) {
                Function f = getFunctionContaining(r.getFromAddress());
                if (f != null) hits.computeIfAbsent(f, k -> new LinkedHashSet<>()).add(s);
            }
        }
        for (Symbol s : currentProgram.getSymbolTable().getAllSymbols(true)) {
            if (!s.getName().equals("Direct3DCreate9Ex") && !s.getName().startsWith("PS_IsRenderingPostFX")) continue;
            for (Reference r : getReferencesTo(s.getAddress())) {
                Function f = getFunctionContaining(r.getFromAddress());
                if (f != null) hits.computeIfAbsent(f, k -> new LinkedHashSet<>()).add("<" + s.getName() + ">");
            }
        }
        for (Map.Entry<Function, Set<String>> e : hits.entrySet()) {
            Function f = e.getKey();
            println("==== FUNCTION " + f.getName() + " at " + f.getEntryPoint() + " size " + f.getBody().getNumAddresses() + " strings " + e.getValue());
            if (f.getBody().getNumAddresses() > 6000) continue;
            DecompileResults r = dec.decompileFunction(f, 180, monitor);
            if (r.decompileCompleted()) println(r.getDecompiledFunction().getC());
        }
    }
}
