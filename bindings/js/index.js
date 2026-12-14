'use strict';
// The addon is weld.node, built beside the weld shared library; WELD_NODE_ADDON names another.
const path = require('node:path');

const addon = require(process.env.WELD_NODE_ADDON || path.join(__dirname, 'build', 'weld.node'));

const ErrorCode = Object.freeze({
  INVALID_PATCH: 1, UNSUPPORTED: 2, LIMITS: 3, OLD_MISMATCH: 4, NEW_MISMATCH: 5, IO: 6, EXISTS: 7, CANCELLED: 8,
  OUT_OF_MEMORY: 9, INVALID_ARGUMENT: 10, BUSY: 11, INTERNAL: 12,
});
const Phase = Object.freeze({ SEARCH: 0, ENCODE: 1, CHECK: 2, REBUILD: 3, WRITE: 4, SCAN: 5, STAGE: 6, COMMIT: 7 });
const Profile = Object.freeze({ BALANCED: 0, FAST: 1, MAX: 2 });
const Codec = Object.freeze({ DEFAULT: 0, ZSTD: 1, LZMA2: 2, LZ4: 3, RAW: 4 });

// The addon's functions are not enumerable, so they are kept on its own exports object.
module.exports = Object.assign(addon, { ErrorCode, Phase, Profile, Codec });
