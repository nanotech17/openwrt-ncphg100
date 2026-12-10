// Rainbow loop for hg100-ring: cycles the 1st colour of the solid pattern
// (0xA0, selected by hg100-ring before this starts) through the hue circle.
// usage: ucode rainbow.uc <period seconds> <brightness %>
// Runs until killed by hg100-ring. 20 updates/s; only channels that changed
// are written, so within a hue segment one I2C write per update and no
// intermediate colours (verified on the device 2026-12-03, CPU ~2%).
// Fade-out: when hg100-ring writes seconds to /tmp/hg100-ring.fade, the
// brightness goes down (quadratic) over that time while the hue keeps
// moving, then the loop exits.
let fs = require("fs");
let fade_file = "/tmp/hg100-ring.fade", fade_ms = 0, fade_start = 0;
let period_ms = +ARGV[0] * 1000, pct = +ARGV[1];
let interval = 50;
let regs = ["0x0a", "0x0b", "0x0c"], prev = [-1, -1, -1];

function now_ms() {
	let c = clock(true);
	return c[0] * 1000 + c[1] / 1000000;
}

let start = now_ms(), next = start;
while (true) {
	let x = int(((now_ms() - start) % period_ms) * 1530 / period_ms);
	let seg = int(x / 255), f = x % 255, c;
	if (seg == 0) c = [255, f, 0];
	else if (seg == 1) c = [255 - f, 255, 0];
	else if (seg == 2) c = [0, 255, f];
	else if (seg == 3) c = [0, 255 - f, 255];
	else if (seg == 4) c = [f, 0, 255];
	else c = [255, 0, 255 - f];
	let k = 1;
	if (!fade_ms && fs.access(fade_file)) {
		fade_ms = +trim(fs.readfile(fade_file)) * 1000;
		fs.unlink(fade_file);
		fade_start = now_ms();
		if (!(fade_ms > 0))
			fade_ms = 1;
	}
	if (fade_ms) {
		let r = 1 - (now_ms() - fade_start) / (fade_ms * 1.0);	// float division
		if (r <= 0) {
			for (let i = 0; i < 3; i++)
				if (prev[i] != 0)
					system(["i2cset", "-y", "1", "0x15", regs[i], "0"]);
			exit(0);
		}
		k = r * r;
	}
	for (let i = 0; i < 3; i++) {
		let v = int(c[i] * pct / 100 * k);
		if (v != prev[i]) {
			system(["i2cset", "-y", "1", "0x15", regs[i], "" + v]);
			prev[i] = v;
		}
	}
	next += interval;
	let wait = next - now_ms();
	if (wait > 0)
		sleep(int(wait));
	else
		next = now_ms();	// fell behind: do not try to catch up
}
