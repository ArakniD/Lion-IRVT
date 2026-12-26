// Flash both cores and start them, by the procedure in SKILL.md. No IDE session needed:
//
//   cd C:/ti/ccs2101/ccs/scripting
//   ../ccs_base/cloudagent/node.exe launcher.mjs <full path to this file>
//
// Attaching resets the unit: stop every slot first. Close any CCS debug session.
const { join } = require("path");
const ROOT = join(__dirname, "../../../../tida-010086/bts_F2837xD_8ch").split("\\").join("/") + "/";
const ds = initScripting();
ds.setScriptingTimeout(120000);
ds.configure(ROOT + "targetConfigs/TMS320F28379D.ccxml");
const c1 = ds.openSession(/CPU1$/);
const c2 = ds.openSession(/CPU2$/);
const sleep = (ms) => Atomics.wait(new Int32Array(new SharedArrayBuffer(4)), 0, 0, ms);
const pc = (s) => "0x" + s.registers.read("PC").toString(16);
c1.target.connect();
c2.target.connect();
if (!c1.target.isHalted()) { c1.target.halt(); }
if (!c2.target.isHalted()) { c2.target.halt(); }
c1.memory.loadProgram(ROOT + "cpu1/bts_F2837xD_8ch_cpu1.out");
console.log("CPU1 loaded");
c2.memory.loadProgram(ROOT + "cpu2/bts_F2837xD_8ch_cpu2.out");
console.log("CPU2 loaded");
c1.target.reset("CPU Reset");
c2.target.reset("CPU Reset");
console.log("reset", pc(c1), pc(c2));
c1.memory.write(0xD00, 0x0B5A, 16);
c2.target.run(false);
sleep(1500);
console.log("CPU2 at", pc(c2), "(expect 0x3fe44e)");
c2.target.run(false);
c1.target.run(false);
sleep(6000);
const ev = (s, x) => { try { return String(s.expressions.evaluate(x)); } catch (e) { return "?"; } };
const a = ev(c1, "vTimer0[0]");
sleep(5000);
console.log("boot", ev(c1, "cpu2BootState"), "tasks", a, "->", ev(c1, "vTimer0[0]"), "beat", ev(c1, "cpu2BeatSeen"),
    "cause", ev(c1, "resetCause"), "count", ev(c1, "resetCount"));
try { c1.target.disconnect(); } catch (e) {}
try { c2.target.disconnect(); } catch (e) {}
ds.shutdown();
