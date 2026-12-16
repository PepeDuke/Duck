// Emscripten JS library: Duck's Http client in the browser (and Node), over
// fetch. It is the native runtime's C API (Http.cpp) call for call, so
// Http.dk compiles for wasm64 unchanged.
//
// The browser decides what native code decides itself: trust (Trust is
// refused), redirects (followed), and which headers a page may send or read
// (CORS). Wait blocks only in a build with JSPI or Asyncify, where it
// suspends Duck code until fetch finishes; elsewhere it cannot block the
// page, so it returns at once and Done is polled each frame.
//
// Handles are request ids, never addresses. Pointers arrive as Numbers
// (Emscripten converts them from the __sig); 64-bit integers arrive as
// BigInt and are returned as BigInt.
addToLibrary({
  $DuckHttp__deps: ['malloc', 'free', '$stringToNewUTF8', '$lengthBytesUTF8'],
  $DuckHttp__postset: 'DuckHttp.requests = new Map(); DuckHttp.lasting = new Map();',
  $DuckHttp: {
    next: 1,
    warned: false,
    // Error values: HttpError in Http.dk.
    None: 0, BadUrl: 1, Connect: 2, Tls: 3, Timeout: 4, TooLarge: 5, Canceled: 6, Unavailable: 7, Other: 8,

    get(handle) {
      return DuckHttp.requests.get(Number(handle));
    },

    text(pointer, size) {
      return new TextDecoder().decode(HEAPU8.slice(pointer, pointer + Number(size)));
    },

    // What native code accepts in a header: no line breaks or NULs, and a
    // name of token characters.
    clean(text, name) {
      if (/[\r\n\0]/.test(text)) return false;
      return name ? /^[!#$%&'*+.^_`|~0-9A-Za-z-]+$/.test(text) : true;
    },

    fail(r, error, message) {
      if (r.error === DuckHttp.None) {
        r.error = error;
        r.message = message;
      }
    },

    finish(r) {
      if (r.timer) clearTimeout(r.timer);
      r.state = 3;
      const waiters = r.waiters;
      r.waiters = [];
      for (const wake of waiters) wake();
    },

    // A string in wasm memory, kept until the request is released; its size
    // goes to `sizeOut`.
    // Without a request (r null) the text is kept for good, once per text.
    give(r, text, sizeOut) {
      {{{ makeSetValue('sizeOut', 0, 'BigInt(lengthBytesUTF8(text))', 'i64') }}};
      if (!r) {
        let pointer = DuckHttp.lasting.get(text);
        if (!pointer) DuckHttp.lasting.set(text, pointer = stringToNewUTF8(text));
        return pointer;
      }
      const pointer = stringToNewUTF8(text);
      r.kept.push(pointer);
      return pointer;
    },

    finished(handle) {
      const r = DuckHttp.get(handle);
      return r && r.state === 3 ? r : null;
    },

    async run(r) {
      let target;
      try {
        target = new URL(r.url, globalThis.location?.href);
      } catch {
        DuckHttp.fail(r, DuckHttp.BadUrl, 'not a URL: ' + r.url);
        return;
      }
      if (target.protocol !== 'http:' && target.protocol !== 'https:') {
        DuckHttp.fail(r, DuckHttp.BadUrl, 'only http and https URLs can be requested: ' + r.url);
        return;
      }
      r.target = target.href;
      r.controller = new AbortController();
      r.timer = setTimeout(() => { r.timedOut = true; r.controller.abort(); }, r.timeout);
      const init = {method: r.method, headers: r.headers, signal: r.controller.signal, redirect: 'follow'};
      if (r.body !== null && r.method !== 'GET' && r.method !== 'HEAD') init.body = r.body;
      try {
        const response = await fetch(target, init);
        r.status = response.status;
        r.responseHeaders = response.headers;
        const declared = Number(response.headers.get('content-length') ?? '0');
        if (declared > r.maxSize) throw new RangeError('too large');
        const parts = [];
        let size = 0;
        if (response.body) {
          const reader = response.body.getReader();
          for (;;) {
            const {done, value} = await reader.read();
            if (done) break;
            size += value.length;
            if (size > r.maxSize) {
              reader.cancel().catch(() => {});
              throw new RangeError('too large');
            }
            parts.push(value);
          }
        }
        const body = new Uint8Array(size);
        let at = 0;
        for (const part of parts) {
          body.set(part, at);
          at += part.length;
        }
        r.response = body;
      } catch (e) {
        r.status = 0;
        r.responseHeaders = null;
        if (r.canceled) DuckHttp.fail(r, DuckHttp.Canceled, 'the request was canceled');
        else if (r.timedOut) DuckHttp.fail(r, DuckHttp.Timeout, 'no response within ' + r.timeout + ' ms');
        else if (e instanceof RangeError) DuckHttp.fail(r, DuckHttp.TooLarge, 'the response is larger than ' + r.maxSize + ' bytes');
        else DuckHttp.fail(r, DuckHttp.Connect, 'the request failed: the server could not be reached, or it does not allow this page to read it (CORS)');
      }
    },
  },

  // The browser decides how it connects.
  duck_http_set_http3__sig: 'ip',
  duck_http_set_http3: (handle) => 0,

  // What its resource timing says: nothing for a server of another origin
  // without a Timing-Allow-Origin header.
  duck_http_protocol__deps: ['$DuckHttp'],
  duck_http_protocol__sig: 'ppp',
  duck_http_protocol: (handle, size) => {
    const r = DuckHttp.finished(handle);
    const entry = r?.target && globalThis.performance?.getEntriesByName?.(r.target, 'resource').at(-1);
    const names = {h3: 'HTTP/3', h2: 'HTTP/2', 'http/1.1': 'HTTP/1.1', 'http/1.0': 'HTTP/1.0'};
    return DuckHttp.give(r, names[entry?.nextHopProtocol] ?? '', size);
  },

  duck_http_create__deps: ['$DuckHttp'],
  duck_http_create__sig: 'ppjpj',
  duck_http_create: (method, methodSize, url, urlSize) => {
    const methodText = DuckHttp.text(method, methodSize);
    const r = {
      id: DuckHttp.next++, state: 0, method: methodText.toUpperCase(), url: DuckHttp.text(url, urlSize),
      headers: [], body: null, timeout: 30000, maxSize: 64 * 1024 * 1024,
      error: DuckHttp.None, message: '', status: 0, response: null, responseHeaders: null,
      kept: [], bodyPointer: 0, waiters: [], controller: null, timer: 0,
    };
    if (!DuckHttp.clean(methodText, true)) DuckHttp.fail(r, DuckHttp.BadUrl, 'not an HTTP method: ' + methodText);
    DuckHttp.requests.set(r.id, r);
    return r.id;
  },

  duck_http_add_header__deps: ['$DuckHttp'],
  duck_http_add_header__sig: 'ippjpj',
  duck_http_add_header: (handle, key, keySize, value, valueSize) => {
    const r = DuckHttp.get(handle);
    if (!r || r.state !== 0) return 0;
    const name = DuckHttp.text(key, keySize), text = DuckHttp.text(value, valueSize);
    if (!DuckHttp.clean(name, true) || !DuckHttp.clean(text, false)) return 0;
    r.headers.push([name, text]);
    return 1;
  },

  duck_http_set_body__deps: ['$DuckHttp'],
  duck_http_set_body__sig: 'ippj',
  duck_http_set_body: (handle, data, size) => {
    const r = DuckHttp.get(handle);
    size = Number(size);
    if (!r || r.state !== 0 || size < 0) return 0;
    r.body = HEAPU8.slice(data, data + size);
    return 1;
  },

  duck_http_set_text__deps: ['$DuckHttp'],
  duck_http_set_text__sig: 'ippj',
  duck_http_set_text: (handle, text, size) => {
    const r = DuckHttp.get(handle);
    size = Number(size);
    if (!r || r.state !== 0 || size < 0) return 0;
    r.body = HEAPU8.slice(text, text + size);
    return 1;
  },

  duck_http_set_timeout__deps: ['$DuckHttp'],
  duck_http_set_timeout__sig: 'vpi',
  duck_http_set_timeout: (handle, milliseconds) => {
    const r = DuckHttp.get(handle);
    if (r && r.state === 0) r.timeout = milliseconds > 0 ? milliseconds : 1;
  },

  duck_http_set_max_size__deps: ['$DuckHttp'],
  duck_http_set_max_size__sig: 'vpj',
  duck_http_set_max_size: (handle, bytes) => {
    const r = DuckHttp.get(handle);
    bytes = Number(bytes);
    if (r && r.state === 0) r.maxSize = bytes > 0 ? bytes : 0;
  },

  // The browser trusts what it trusts: a page cannot add an authority.
  duck_http_set_trust__sig: 'ippj',
  duck_http_set_trust: (handle, path, size) => 0,

  duck_http_start__deps: ['$DuckHttp'],
  duck_http_start__sig: 'ip',
  duck_http_start: (handle) => {
    const r = DuckHttp.get(handle);
    if (!r || r.state !== 0) return 0;
    if (r.error !== DuckHttp.None) {  // refused while it was built: done at once
      DuckHttp.finish(r);
      return 1;
    }
    r.state = 1;
    DuckHttp.run(r).finally(() => DuckHttp.finish(r));
    return 1;
  },

  duck_http_done__deps: ['$DuckHttp'],
  duck_http_done__sig: 'ip',
  duck_http_done: (handle) => {
    const r = DuckHttp.get(handle);
    return !r || r.state === 3 ? 1 : 0;
  },

  duck_http_wait__deps: ['$DuckHttp'],
  duck_http_wait__sig: 'ipi',
#if ASYNCIFY
  // Suspends Duck code until the response arrives or `milliseconds` pass.
  duck_http_wait__async: true,
  duck_http_wait: async (handle, milliseconds) => {
    const r = DuckHttp.get(handle);
    if (!r) return 1;
    if (r.state === 1) {
      await new Promise((wake) => {
        r.waiters.push(wake);
        if (milliseconds >= 0) setTimeout(wake, milliseconds);
      });
    }
    return r.state === 3 ? 1 : 0;
  },
#else
  // Without JSPI or Asyncify nothing can block the page: poll Done instead.
  duck_http_wait: (handle, milliseconds) => {
    const r = DuckHttp.get(handle);
    if (!r || r.state === 3) return 1;
    if (milliseconds && !DuckHttp.warned) {
      DuckHttp.warned = true;
      console.warn('Duck: Http Wait and WaitFor return at once without JSPI. Set jspi = true in the project\'s [web] table, or poll Done.');
    }
    return 0;
  },
#endif

  duck_http_cancel__deps: ['$DuckHttp'],
  duck_http_cancel__sig: 'vp',
  duck_http_cancel: (handle) => {
    const r = DuckHttp.get(handle);
    if (!r || r.state === 3) return;
    r.canceled = true;
    if (r.state === 0) {
      DuckHttp.fail(r, DuckHttp.Canceled, 'the request was canceled');
      DuckHttp.finish(r);
    } else {
      r.controller?.abort();
    }
  },

  duck_http_release__deps: ['$DuckHttp'],
  duck_http_release__sig: 'vp',
  duck_http_release: (handle) => {
    const r = DuckHttp.get(handle);
    if (!r) return;
    if (r.state === 1) {
      r.canceled = true;
      r.controller?.abort();
    }
    for (const pointer of r.kept) _free(pointer);
    if (r.bodyPointer) _free(r.bodyPointer);
    r.kept = [];
    r.bodyPointer = 0;
    DuckHttp.requests.delete(r.id);
  },

  duck_http_status__deps: ['$DuckHttp'],
  duck_http_status__sig: 'ip',
  duck_http_status: (handle) => DuckHttp.finished(handle)?.status ?? 0,

  duck_http_error__deps: ['$DuckHttp'],
  duck_http_error__sig: 'ip',
  duck_http_error: (handle) => DuckHttp.finished(handle)?.error ?? 0,

  duck_http_message__deps: ['$DuckHttp'],
  duck_http_message__sig: 'ppp',
  duck_http_message: (handle, size) => {
    const r = DuckHttp.finished(handle);
    return DuckHttp.give(r, r ? r.message : '', size);
  },

  duck_http_body__deps: ['$DuckHttp'],
  duck_http_body__sig: 'ppp',
  duck_http_body: (handle, size) => {
    const r = DuckHttp.finished(handle);
    if (!r || !r.response || !r.response.length) return DuckHttp.give(null, '', size);
    if (!r.bodyPointer) {
      r.bodyPointer = _malloc(r.response.length);
      HEAPU8.set(r.response, r.bodyPointer);
    }
    {{{ makeSetValue('size', 0, 'BigInt(r.response.length)', 'i64') }}};
    return r.bodyPointer;
  },

  duck_http_copy_body__deps: ['$DuckHttp'],
  duck_http_copy_body__sig: 'jppj',
  duck_http_copy_body: (handle, to, size) => {
    const r = DuckHttp.finished(handle);
    if (!r || !r.response) return 0n;
    size = Number(size);
    const total = r.response.length;
    if (to && size > 0) HEAPU8.set(r.response.subarray(0, Math.min(size, total)), to);
    return BigInt(total);
  },

  duck_http_header__deps: ['$DuckHttp'],
  duck_http_header__sig: 'pppjp',
  duck_http_header: (handle, key, keySize, size) => {
    const r = DuckHttp.finished(handle);
    const value = r?.responseHeaders?.get(DuckHttp.text(key, keySize)) ?? '';
    return DuckHttp.give(r, value, size);
  },

  // HttpServer has no browser side: a page cannot listen. Http.dk's server
  // calls link to these, and Serve gives a server that is not listening.
  $DuckHttpServer__deps: ['$DuckHttp'],
  $DuckHttpServer: {
    message: 'HttpServer is not available in a browser',
  },
  duck_http_server_start__sig: 'ppji',
  duck_http_server_start: (address, addressSize, port) => 0,
  duck_http_server_start_tls__sig: 'ppjipjpj',
  duck_http_server_start_tls: (address, addressSize, port, certificate, certificateSize, key, keySize) => 0,
  duck_http_server_certificate__sig: 'ippjpj',
  duck_http_server_certificate: (handle, certificate, certificateSize, key, keySize) => 0,
  duck_http_server_stop__sig: 'vp',
  duck_http_server_stop: (handle) => {},
  duck_http_server_release__sig: 'vp',
  duck_http_server_release: (handle) => {},
  duck_http_server_listening__sig: 'ip',
  duck_http_server_listening: (handle) => 0,
  duck_http_server_message__deps: ['$DuckHttpServer'],
  duck_http_server_message__sig: 'ppp',
  duck_http_server_message: (handle, size) => DuckHttp.give(null, DuckHttpServer.message, size),
  duck_http_server_port__sig: 'ip',
  duck_http_server_port: (handle) => 0,
  duck_http_server_max_body__sig: 'vpj',
  duck_http_server_max_body: (handle, bytes) => {},
  duck_http_server_timeouts__sig: 'vpii',
  duck_http_server_timeouts: (handle, request, idle) => {},
  duck_http_server_http3__sig: 'ip',
  duck_http_server_http3: (handle) => 0,
  duck_http_server_certificate_hash__deps: ['$DuckHttp'],
  duck_http_server_certificate_hash__sig: 'ppp',
  duck_http_server_certificate_hash: (handle, size) => DuckHttp.give(null, '', size),
  duck_http_request_session__sig: 'ip',
  duck_http_request_session: (handle) => 0,
  duck_http_server_wait__sig: 'ipi',
  duck_http_server_wait: (handle, milliseconds) => 0,
  duck_http_server_next__sig: 'pp',
  duck_http_server_next: (handle) => 0,
  duck_http_request_release__sig: 'vp',
  duck_http_request_release: (handle) => {},
  duck_http_request_method__deps: ['$DuckHttp'],
  duck_http_request_method__sig: 'ppp',
  duck_http_request_method: (handle, size) => DuckHttp.give(null, '', size),
  duck_http_request_protocol__deps: ['$DuckHttp'],
  duck_http_request_protocol__sig: 'ppp',
  duck_http_request_protocol: (handle, size) => DuckHttp.give(null, '', size),
  duck_http_request_target__deps: ['$DuckHttp'],
  duck_http_request_target__sig: 'ppp',
  duck_http_request_target: (handle, size) => DuckHttp.give(null, '', size),
  duck_http_request_path__deps: ['$DuckHttp'],
  duck_http_request_path__sig: 'ppp',
  duck_http_request_path: (handle, size) => DuckHttp.give(null, '', size),
  duck_http_request_address__deps: ['$DuckHttp'],
  duck_http_request_address__sig: 'ppp',
  duck_http_request_address: (handle, size) => DuckHttp.give(null, '', size),
  duck_http_request_body__deps: ['$DuckHttp'],
  duck_http_request_body__sig: 'ppp',
  duck_http_request_body: (handle, size) => DuckHttp.give(null, '', size),
  duck_http_request_query__deps: ['$DuckHttp'],
  duck_http_request_query__sig: 'pppjpp',
  duck_http_request_query: (handle, key, keySize, found, size) => {
    {{{ makeSetValue('found', 0, '0', 'i32') }}};
    return DuckHttp.give(null, '', size);
  },
  duck_http_request_header__deps: ['$DuckHttp'],
  duck_http_request_header__sig: 'pppjp',
  duck_http_request_header: (handle, key, keySize, size) => DuckHttp.give(null, '', size),
  duck_http_request_copy_body__sig: 'jppj',
  duck_http_request_copy_body: (handle, to, size) => 0n,
  duck_http_request_replied__sig: 'ip',
  duck_http_request_replied: (handle) => 1,
  duck_http_request_add_header__sig: 'ippjpj',
  duck_http_request_add_header: (handle, key, keySize, value, valueSize) => 0,
  duck_http_request_reply__sig: 'ipipjpj',
  duck_http_request_reply: (handle, status, body, size, type, typeSize) => 0,
  duck_http_request_reply_text__sig: 'ipipjpj',
  duck_http_request_reply_text: (handle, status, body, size, type, typeSize) => 0,
});
