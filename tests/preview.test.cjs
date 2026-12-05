const {test} = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');

// Run the script shipped in preview.html. The parser tests only need a stub page.
const html = fs.readFileSync(path.join(__dirname, '..', 'preview.html'), 'utf8');
const script = html.match(/<script>([\s\S]*?)<\/script>/);
assert.ok(script, 'Expected the inline camera preview script in preview.html');
const element = {getContext: () => ({}), addEventListener() {}};
const browser = vm.createContext({
  document: {querySelector: () => element}, navigator: {}, performance,
});
vm.runInContext(script[1], browser, {filename: 'preview.html'});
const {FrameParser, crc32, displayFrame} = vm.runInContext('({FrameParser, crc32, displayFrame})', browser);

// Binary test data includes a newline. The CRC is an independent known value.
const payload = Buffer.from([0xff, 0xd8, 0x0a, 0x00, 0xe3, 0xff, 0xd9]);
const crc = '7c08ea56';

// A real header pair refers to the same JPEG. Override the first CRC to simulate stale text.
function headers(captionCrc = crc) {
  return Buffer.from(`ECAP1 ${captionCrc} A cup.\nECAM1 ${payload.length} ${crc} 1\n`);
}

test('split serial reads preserve JPEG bytes, face count and matching caption', () => {
  const parser = new FrameParser();
  const packets = [];
  const lines = [];
  const wire = Buffer.concat([headers(), payload, Buffer.from('\nESTANDBY\n')]);
  // Three-byte reads split both text headers and the JPEG itself.
  for (let offset = 0; offset < wire.length; offset += 3) {
    packets.push(...parser.read(wire.subarray(offset, offset + 3), line => lines.push(line)));
  }
  // The trailing standby notice must come back as text after the JPEG ends.
  assert.equal(packets.length, 1);
  const [packet] = packets;
  assert.deepEqual(Buffer.from(packet.bytes), payload);
  assert.equal(packet.caption, 'A cup.');
  assert.equal(packet.faces, 1);
  assert.equal(packet.checksum, Number.parseInt(crc, 16));
  assert.equal(crc32(packet.bytes), packet.checksum, 'Intact payload must verify');
  assert.deepEqual(lines, ['ESTANDBY']);
});

test('a stale caption is discarded and a flipped payload byte is rejected before display', async () => {
  const parser = new FrameParser();
  // Leave the advertised CRC intact when flipping a bit in the JPEG.
  const damaged = Buffer.from(payload);
  damaged[3] ^= 1;
  const [packet] = parser.read(Buffer.concat([headers('12345678'), damaged]), () => {});
  assert.equal(packet.caption, null, 'A caption must belong to the same image');
  await assert.rejects(displayFrame({}, packet), /USB frame was damaged/);
});
