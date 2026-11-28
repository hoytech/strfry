import { createHash } from "node:crypto";

// A minimal NIP-77 (negentropy protocol v1) client. It is just enough to list the ids a relay holds
// for a filter, by syncing against an empty local set.

const PROTOCOL_VERSION = 0x61;
const MODE_FINGERPRINT = 1;
const MODE_ID_LIST = 2;
const ID_SIZE = 32;
const FINGERPRINT_SIZE = 16;

function encodeVarInt(n) {
  const bytes = [n & 0x7f];
  while ((n = Math.floor(n / 128)) > 0) bytes.unshift((n & 0x7f) | 0x80);
  return Buffer.from(bytes);
}

// The first message of a sync in which the client has no events: one range that covers everything,
// carrying the fingerprint of the empty set.
export function emptySetNegentropyMessage() {
  const fingerprint = createHash("sha256")
    .update(Buffer.concat([Buffer.alloc(ID_SIZE), encodeVarInt(0)]))
    .digest()
    .subarray(0, FINGERPRINT_SIZE);

  return Buffer.concat([
    Buffer.from([PROTOCOL_VERSION]),
    encodeVarInt(0), // upper bound timestamp: infinity
    encodeVarInt(0), // upper bound id prefix length
    encodeVarInt(MODE_FINGERPRINT),
    fingerprint,
  ]).toString("hex");
}

// The ids that a relay lists in its reply. A relay only lists ids when the range is small, so a
// reply that holds fingerprints instead is an error.
export function idsInNegentropyMessage(hex) {
  const buf = Buffer.from(hex, "hex");
  let pos = 0;

  const readVarInt = () => {
    let n = 0;
    while (true) {
      if (pos >= buf.length) throw new Error("truncated negentropy message");
      const byte = buf[pos++];
      n = n * 128 + (byte & 0x7f);
      if (byte < 0x80) return n;
    }
  };

  if (buf[pos++] !== PROTOCOL_VERSION) {
    throw new Error("unexpected negentropy protocol version");
  }

  const ids = [];

  while (pos < buf.length) {
    readVarInt(); // upper bound timestamp
    const prefixLength = readVarInt(); // upper bound id prefix
    pos += prefixLength;

    const mode = readVarInt();
    if (mode === MODE_ID_LIST) {
      const count = readVarInt();
      for (let i = 0; i < count; i++) {
        if (pos + ID_SIZE > buf.length) throw new Error("truncated negentropy message");
        ids.push(buf.subarray(pos, pos + ID_SIZE).toString("hex"));
        pos += ID_SIZE;
      }
    } else if (mode === MODE_FINGERPRINT) {
      throw new Error("relay replied with a fingerprint, not a list of ids");
    }
  }

  return ids;
}
