/* io_library.js: Emscripten JS library shim routing C gps_read() to Module.gpsRead(), and gps_have() and gps_wrong()
 * (files on a web server, step 45) to Module.gpsHave() and Module.gpsWrong(). */
addToLibrary({
  gps_have: function (handle, off, len, ask) {
    try {
      return Module.gpsHave(handle | 0, off, len, ask | 0) | 0;
    } catch (_e) {
      return -1; /* not here, and no more wanted: the question ends */
    }
  },
  gps_wrong: function (handle, off, len) {
    Module.gpsWrong(handle | 0, off, len);
  },
  gps_read: function (handle, ptr, len, off) {
    if (typeof Module === "undefined" || typeof Module.gpsRead !== "function") {
      return -5; /* -EIO */
    }
    try {
      const ulen = len >>> 0;
      const r = Module.gpsRead(handle | 0, ptr >>> 0, ulen, off);
      if (typeof r !== "number" || !Number.isInteger(r) || r < -2147483647 || r > ulen) {
        return -5; /* -EIO: reject non-integers, wraparounds, or out-of-range byte counts */
      }
      return r | 0;
    } catch (_e) {
      return -5; /* -EIO: fail closed on any host exception (e.g. NotReadableError) */
    }
  },
});
