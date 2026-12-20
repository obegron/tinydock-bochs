// emscripten --js-library for the TinyEMU network filesystem (tinyemu/fs_wget.c).
// Same behaviour as TinyEMU's js/lib.js: fetch with XMLHttpRequest, which the
// host provides (tinydock's emulator worker installs an XHR that serves the
// dist directory and the /.fscmd agent channel).
addToLibrary({
  emscripten_async_wget3_data__deps: ['$getWasmTableEntry', '$UTF8ToString', 'malloc', 'free'],
  emscripten_async_wget3_data: function (url, request, user, password, post_data, post_data_len,
                                         arg, free_, onload, onerror, onprogress) {
    const _url = UTF8ToString(url), _request = UTF8ToString(request);
    const http = new XMLHttpRequest();
    http.open(_request, _url, true);
    http.responseType = 'arraybuffer';
    if (user) {
      http.setRequestHeader('Authorization',
        'Basic ' + btoa(UTF8ToString(user) + ':' + (password ? UTF8ToString(password) : '')));
    }
    const fail = () => { if (onerror) getWasmTableEntry(onerror)(0, arg, http.status, 0); };
    http.onload = () => {
      if (http.status == 200 || _url.substr(0, 4).toLowerCase() != 'http') {
        const data = new Uint8Array(http.response);
        const buf = _malloc(data.length);
        HEAPU8.set(data, buf);
        if (onload) getWasmTableEntry(onload)(0, arg, buf, data.length);
        if (free_) _free(buf);
      } else {
        fail();
      }
    };
    http.onerror = fail;
    if (_request == 'POST') {
      http.setRequestHeader('Content-type', 'application/octet-stream');
      http.send(HEAPU8.slice(post_data, post_data + post_data_len));
    } else {
      http.send(null);
    }
    return 0;
  },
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
