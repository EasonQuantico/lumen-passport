// tools/backscreen/_console_encode_probe.js
// Run the web console's Protocol.encodeBand under node and dump the bytes as hex, so the
// Python reference implementation can compare them byte for byte (the same 24 B header +
// RGB565LE payload the firmware produces).
//
// Usage: node tools/backscreen/_console_encode_probe.js [console-check.js] [out.hex] [whole-frame.hex]
const fs = require('fs');
const path = require('path');

const here = __dirname;
const jsFile = process.argv[2] || path.join(here, '.console-check.js');
const hexFile = process.argv[3] || path.join(here, '.console.hex');
const wholeHexFile = process.argv[4] || '';

const src = fs.readFileSync(jsFile, 'utf8');

const start = src.indexOf('var Protocol = (function () {');
if (start < 0) throw new Error('Protocol block not found');
const endMarker = '\n})();';
const end = src.indexOf(endMarker, start);
if (end < 0) throw new Error('Protocol block end not found');
const block = src.slice(start, end + endMarker.length);

// Use Function rather than eval: the inner `var Protocol` would clash with the outer one
const Protocol = new Function(block + '\nreturn Protocol;')();

// Same payload the Python side uses: one band, byte i % 256. Dimensions come from the
// page itself so a geometry change cannot leave the probe testing an old band shape.
const rows = Protocol.BAND_ROWS;
const w = Protocol.W;
const payload = new Uint8Array(w * rows * 2);
for (let i = 0; i < payload.length; i++) payload[i] = i % 256;

const buf = Protocol.encodeBand(Protocol.STATUS_H, rows, payload, 1, 1234);
const hex = Buffer.from(buf).toString('hex');
// Write the file directly: a PowerShell `>` redirect would emit UTF-16, which Python
// cannot read back.
fs.writeFileSync(hexFile, hex, 'ascii');

// Whole-frame contract: packAsync returns one RGB565 frame, and frameHex must split it
// into sequential device bands with a fresh sequence number for each packet. The
// deterministic byte pattern also lets Python compare every byte with the reference.
if (wholeHexFile) {
  const wholePayload = new Uint8Array(Protocol.W * Protocol.VIEW_H * 2);
  for (let i = 0; i < wholePayload.length; i++) wholePayload[i] = (i * 17 + 29) % 256;
  const packets = Protocol.frameHex(wholePayload, 987654);
  const lines = packets.map((packet) => Buffer.from(packet).toString('hex'));
  fs.writeFileSync(wholeHexFile, lines.join('\n') + '\n', 'ascii');
  process.stdout.write(`whole-frame packets: ${packets.length} sizes: ${packets.map((p) => p.byteLength).join(',')}\n`);
}
process.stdout.write(hex.slice(0, 64) + `... (${buf.byteLength} B)\n`);
