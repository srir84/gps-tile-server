/* io_library.js: Emscripten JS library shim routing C gps_read() to Module.gpsRead(). */
addToLibrary({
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
