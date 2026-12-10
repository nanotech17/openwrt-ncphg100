// Fade-out for hg100-ring: lowers the 1st colour of the selected pattern
// (solid 0xA0) from R,G,B to 0 over the given seconds, 20 steps/s,
// quadratic curve (fast at first, slow near black). Only changed channels
// are written. The ring itself is turned off by hg100-ring afterwards.
// usage: ucode fade.uc <seconds> <r> <g> <b>   (verified look: 2026-12-03)
let steps = +ARGV[0] * 20, c = [+ARGV[1], +ARGV[2], +ARGV[3]];
let regs = ["0x0a", "0x0b", "0x0c"], prev = [c[0], c[1], c[2]];

function now_ms() {
	let t = clock(true);
	return t[0] * 1000 + t[1] / 1000000;
}

let next = now_ms();
for (let s = 1; s <= steps; s++) {
	// integers only: ucode "/" on two integers truncates
	let left = (steps - s) * (steps - s);
	for (let i = 0; i < 3; i++) {
		let v = int(c[i] * left / (steps * steps));
		if (v != prev[i]) {
			system(["i2cset", "-y", "1", "0x15", regs[i], "" + v]);
			prev[i] = v;
		}
	}
	next += 50;
	let wait = next - now_ms();
	if (wait > 0)
		sleep(int(wait));
}
