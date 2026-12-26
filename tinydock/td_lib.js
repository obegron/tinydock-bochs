// emscripten --js-library for the TinyEMU network filesystem (tinyemu/fs_wget.c).
// Same behaviour as TinyEMU's js/lib.js: fetch with XMLHttpRequest, which the
// host provides (tinydock's emulator worker installs an XHR that serves the
// dist directory and the /.fscmd agent channel).
addToLibrary({
  // Monotonic host time in ms for Bochs's realtime sync (osdep.cc). A
  // snapshot restore replaces Module.tdNow to continue the captured clock.
  td_now: function () {
    return Module.tdNow ? Module.tdNow() : performance.now();
  },
  emscripten_async_wget3_data__deps: ['$getWasmTableEntry', '$UTF8ToString', 'malloc', 'free'],
  emscripten_async_wget3_data: function (url, request, user, password, post_data, post_data_len,
                                         arg, free_, onload, onerror, onprogress) {
    const _url = UTF8ToString(url), _request = UTF8ToString(request);
    // Pending requests, by handle: a snapshot capture needs to see them and
    // complete the agent's long poll after a restore (Module.tdRequests).
    const requests = Module.tdRequests ??= new Map();
    const handle = Module.tdNextRequest = (Module.tdNextRequest || 0) + 1;
    requests.set(handle, { url: _url, arg, onload, onerror, free: free_ });
    const http = new XMLHttpRequest();
    http.open(_request, _url, true);
    http.responseType = 'arraybuffer';
    if (user) {
      http.setRequestHeader('Authorization',
        'Basic ' + btoa(UTF8ToString(user) + ':' + (password ? UTF8ToString(password) : '')));
    }
    const fail = () => {
      if (!requests.delete(handle)) return;
      if (onerror) getWasmTableEntry(onerror)(handle, arg, http.status, 0);
    };
    http.onload = () => {
      if (http.status == 200 || _url.substr(0, 4).toLowerCase() != 'http') {
        if (!requests.delete(handle)) return;
        const data = new Uint8Array(http.response);
        const buf = _malloc(data.length);
        HEAPU8.set(data, buf);
        if (onload) getWasmTableEntry(onload)(handle, arg, buf, data.length);
        if (free_) _free(buf);
      } else {
        fail();
      }
    };
    http.onerror = fail;
    if (_request == 'POST') {
      http.setRequestHeader('Content-type', 'application/octet-stream');
      // Pointers above 2 GiB arrive as negative numbers: convert them.
      http.send(HEAPU8.slice(post_data >>> 0, (post_data >>> 0) + post_data_len));
    } else {
      http.send(null);
    }
    return handle;
  },
  // Part of a file of the root filesystem, for fs_net.c: the bytes read, or -1.
  // A host that has the files gives Module.tdReadFile(url, offset, target) and
  // the emulator keeps no copy of them. count 0 asks if it can read this file.
  td_host_read__deps: ['$UTF8ToString'],
  td_host_read: function (url, offset, buf, count) {
    if (!Module.tdReadFile) return -1;
    buf >>>= 0;
    return Module.tdReadFile(UTF8ToString(url), offset, HEAPU8.subarray(buf, buf + count));
  },
  // Module.tdCacheFiles: the guest may cache the contents of unchanged files of
  // the root filesystem (see README.md for what its kernel needs).
  td_cache_files: function () { return Module.tdCacheFiles ? 1 : 0; },
  // Root filesystem URL (malloc'd, or 0) and readiness, for wasm.cc.
  td_rootfs_url__deps: ['$stringToNewUTF8'],
  td_rootfs_url: function () {
    return Module.tdRootfsUrl ? stringToNewUTF8(Module.tdRootfsUrl) : 0;
  },
  // Guest-to-host packet, as JSLinux's net_recv_packet: the host's
  // net_state.recv_packet() must use or copy the bytes before returning.
  td_net_send: function (buf, len) {
    if (typeof net_state == 'object' && net_state) net_state.recv_packet(HEAPU8.subarray(buf, buf + len));
  },
  // Direct kernel boot (wasm.cc): bzImage bytes and boot line from the host.
  td_kernel_image__deps: ['malloc'],
  td_kernel_image: function (lenp) {
    const k = Module.tdKernel;
    if (!k) return 0;
    const p = _malloc(k.length);
    HEAPU8.set(k, p);
    HEAP32[lenp >> 2] = k.length;
    return p;
  },
  td_kernel_cmdline__deps: ['$stringToNewUTF8'],
  td_kernel_cmdline: function () {
    return stringToNewUTF8(Module.tdCmdline || '');
  },
  td_net_enabled: function () {
    return Module.tdNetEnabled ? 1 : 0;
  },
  td_rootfs_ready: function () {
    if (Module.tdRootfsReady) Module.tdRootfsReady();
  },
  // Guest-to-host file export (JSLinux's download link): not used.
  fs_export_file: function (filename, buf, len) {},
  fs_wget_update_downloading: function (flag) {
    if (typeof update_downloading == 'function') update_downloading(!!flag);
  },
});
