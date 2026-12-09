// Generates an ESP-IDF NVS v2 partition binary (matching nvs_partition_gen.py)
// for the "app_cfg" namespace at offset 0x9000 (size 0x6000 = 24 KB).

export const NVS_PARTITION_OFFSET = 0x9000;
export const NVS_PARTITION_SIZE = 0x6000; // 24 KB (6 pages of 4096 bytes)

const PAGE_SIZE = 4096;
const FIRST_ENTRY_OFFSET = 64;
const SINGLE_ENTRY_SIZE = 32;
const MAX_ENTRIES = 126;

const PAGE_ACTIVE = 0xfffffffe;
const PAGE_VERSION2 = 0xfe;

const TYPE_U8 = 0x01;
const TYPE_SZ = 0x21;
const CHUNK_ANY = 0xff;

const encoder = new TextEncoder();

const CRC32_TABLE = (() => {
  const table = new Uint32Array(256);
  for (let i = 0; i < 256; i++) {
    let c = i;
    for (let k = 0; k < 8; k++) {
      c = c & 1 ? 0xedb88320 ^ (c >>> 1) : c >>> 1;
    }
    table[i] = c >>> 0;
  }
  return table;
})();

/**
 * Matches Python's zlib.crc32(data, 0xFFFFFFFF) used by ESP-IDF nvs_partition_gen.py.
 */
export function nvsCrc32(bytes) {
  let crc = 0; // (0xFFFFFFFF ^ 0xFFFFFFFF) === 0
  for (let i = 0; i < bytes.length; i++) {
    crc = CRC32_TABLE[(crc ^ bytes[i]) & 0xff] ^ (crc >>> 8);
  }
  return (crc ^ 0xffffffff) >>> 0;
}

function writeUint16LE(buf, offset, val) {
  buf[offset] = val & 0xff;
  buf[offset + 1] = (val >>> 8) & 0xff;
}

function writeUint32LE(buf, offset, val) {
  buf[offset] = val & 0xff;
  buf[offset + 1] = (val >>> 8) & 0xff;
  buf[offset + 2] = (val >>> 16) & 0xff;
  buf[offset + 3] = (val >>> 24) & 0xff;
}

function computeEntryHeaderCrc(entry) {
  const crcData = new Uint8Array(28);
  crcData.set(entry.subarray(0, 4), 0);
  crcData.set(entry.subarray(8, 32), 4);
  return nvsCrc32(crcData);
}

function markEntryWritten(page, entryNum) {
  const bitnum = entryNum * 2;
  const byteIdx = bitnum >> 3;
  const bitOffset = bitnum & 7;
  page[32 + byteIdx] &= ~(1 << bitOffset);
}

function writeEntryBytes(page, entryNum, data, entryCount) {
  const start = FIRST_ENTRY_OFFSET + entryNum * SINGLE_ENTRY_SIZE;
  page.set(data, start);
  for (let i = 0; i < entryCount; i++) {
    markEntryWritten(page, entryNum + i);
  }
}

function writeKey(entry, key) {
  const keyBytes = encoder.encode(key);
  if (keyBytes.length === 0 || keyBytes.length > 15) {
    throw new Error(`Invalid NVS key "${key}"`);
  }
  entry.fill(0, 8, 24);
  entry.set(keyBytes, 8);
}

/**
 * Builds a 24 KB ESP-IDF NVS v2 binary containing the "app_cfg" namespace.
 * @param {{ wifiSsid?: string, wifiPass?: string, baseUrl?: string, deviceName?: string }} cfg
 * @returns {Uint8Array}
 */
export function buildAppConfigNvsBinary(cfg) {
  const out = new Uint8Array(NVS_PARTITION_SIZE);
  out.fill(0xff);

  const page = out.subarray(0, PAGE_SIZE);
  writeUint32LE(page, 0, PAGE_ACTIVE);
  writeUint32LE(page, 4, 0); // page sequence number
  page[8] = PAGE_VERSION2;
  writeUint32LE(page, 28, nvsCrc32(page.subarray(4, 28)));

  let entryNum = 0;

  // 1. Namespace entry ("app_cfg" -> index 1)
  const nsEntry = new Uint8Array(32).fill(0xff);
  nsEntry[0] = 0; // namespace index 0 = namespace registry
  nsEntry[1] = TYPE_U8;
  nsEntry[2] = 1; // span
  nsEntry[3] = CHUNK_ANY;
  writeKey(nsEntry, "app_cfg");
  nsEntry[24] = 1; // assigned namespace index = 1
  writeUint32LE(nsEntry, 4, computeEntryHeaderCrc(nsEntry));
  writeEntryBytes(page, entryNum, nsEntry, 1);
  entryNum += 1;

  // 2. String entries
  const pairs = [
    ["wifi_ssid", cfg.wifiSsid ?? ""],
    ["wifi_pass", cfg.wifiPass ?? ""],
    ["base_url", (cfg.baseUrl ?? "").replace(/\/+$/, "")],
    ["device_name", cfg.deviceName ?? ""],
  ];

  for (const [key, value] of pairs) {
    if (value === undefined || value === null || value === "") {
      continue;
    }
    const raw = encoder.encode(value);
    const data = new Uint8Array(raw.length + 1);
    data.set(raw, 0);
    data[raw.length] = 0; // NUL-terminated string as expected by nvs_get_str

    const dataEntries = Math.ceil(data.length / SINGLE_ENTRY_SIZE);
    const totalEntries = 1 + dataEntries;
    if (entryNum + totalEntries > MAX_ENTRIES) {
      throw new Error("NVS page capacity exceeded.");
    }

    const header = new Uint8Array(32).fill(0xff);
    header[0] = 1; // namespace index 1 ("app_cfg")
    header[1] = TYPE_SZ;
    header[2] = totalEntries;
    header[3] = CHUNK_ANY;
    writeKey(header, key);
    writeUint16LE(header, 24, data.length);
    writeUint32LE(header, 28, nvsCrc32(data));
    writeUint32LE(header, 4, computeEntryHeaderCrc(header));

    writeEntryBytes(page, entryNum, header, 1);
    entryNum += 1;
    writeEntryBytes(page, entryNum, data, dataEntries);
    entryNum += dataEntries;
  }

  return out;
}
