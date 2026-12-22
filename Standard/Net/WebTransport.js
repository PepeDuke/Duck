// Emscripten JS library: WebTransport.dk's functions over the browser's own
// WebTransport. A stream's record holds one pending write and one input chunk.
// A session's holds a short queue of datagrams each way, so a game that runs
// once a frame can move many at a time.
// Duck owns the public handles. Promise continuations check local close before
// accessing registrations, which may have been destroyed inside a callback.
addToLibrary({
  $DuckWT__deps: ['$UTF16ToString', '$safeSetTimeout', 'malloc', 'calloc', 'free'],
  $DuckWT__postset: 'DuckWT.records = new Map();',
  $DuckWT: {
    next: 1,
    MaxDatagrams: 256, // that arrived; then the oldest go
    MaxSending: 64,
    MaxArrived: 16,    // streams waiting for NextStream
    record(parent) {
      if (DuckWT.next > 0x7fffffff) return null;
      const r = {id: DuckWT.next++, parent, state: 0, children: new Set(),
                 watch: [], registered: [], offset: 0, input: null, terminal: null, openResult: 0,
                 datagrams: [], sending: 0, arrived: []};
      DuckWT.records.set(r.id, r);
      if (parent) parent.children.add(r);
      return r;
    },

    drop(r, kind) {
      const h = r.watch[kind];
      if (!h) return;
      r.watch[kind] = null;
      {{{ makeDynCall('vp', 'h.drop') }}}(h.context);
      _free(h.context);
      {{{ runtimeKeepalivePop() }}}
    },

    dispatch(r, kind, bytes, status) {
      const h = r.watch[kind];
      const data = bytes?.length ? _malloc(bytes.length) : 0;
      try {
        if (bytes?.length) HEAPU8.set(bytes, data);
        {{{ makeDynCall('vpipi', 'h.dispatch') }}}(h.context, kind, data, status);
      } finally {
        if (data) _free(data);
      }
    },

    // The chunk or datagram to read next, or null.
    front(r) {
      return r.parent ? r.input : r.datagrams[0] ?? null;
    },

    notify(r) {
      if (r.closed || r.scheduled) return;
      const connected = r.watch[0] && r.openResult !== 0;
      const readable = r.watch[1] && (DuckWT.front(r) !== null || r.terminal !== null);
      if (!connected && !readable) return;
      r.scheduled = true;
      safeSetTimeout(() => {
        r.scheduled = false;
        if (r.closed) return;
        if (r.watch[0] && r.openResult !== 0) {
          try { DuckWT.dispatch(r, 0, null, r.openResult); }
          finally { DuckWT.drop(r, 0); }
        }
        if (r.closed || !r.watch[1]) return;
        const input = DuckWT.front(r);
        if (input !== null) {
          const count = r.parent ? Math.min(4096, input.length - r.offset) : input.length;
          const bytes = input.subarray(r.offset, r.offset + count);
          DuckWT.consume(r, count);
          DuckWT.dispatch(r, 1, bytes, count);
          DuckWT.notify(r);
        } else if (r.terminal !== null) {
          try { DuckWT.dispatch(r, 1, null, r.terminal); }
          finally { DuckWT.drop(r, 1); }
        }
      }, 0);
    },

    consume(r, count) {
      if (!r.parent) {
        r.datagrams.shift();
        return;
      }
      r.offset += count;
      if (r.offset === r.input.length) {
        r.input = null;
        r.offset = 0;
        DuckWT.pull(r);
      }
    },

    pull(r) {
      if (!r.reader || r.closed || r.reading || r.input !== null || r.terminal !== null) return;
      r.reading = true;
      // BYOB bounds stream reads independently of the sender's write sizes.
      const read = r.parent ? r.reader.read(new Uint8Array(4096)) : r.reader.read();
      read.then(({done, value}) => {
        r.reading = false;
        if (r.closed) return;
        if (done) r.terminal = r.parent ? 0 : -1;
        else if (!r.parent && value.byteLength > 65535) {
          r.terminal = -1;
          r.reader.cancel().catch(() => {});
        } else if (!r.parent) {
          if (r.datagrams.length >= DuckWT.MaxDatagrams) r.datagrams.shift();
          r.datagrams.push(value);
          DuckWT.pull(r);
        } else if (!value.length) {
          DuckWT.pull(r);
        } else {
          r.input = value;
        }
        DuckWT.notify(r);
      }, () => {
        r.reading = false;
        if (!r.closed) { r.terminal = -1; DuckWT.notify(r); }
      });
    },

    attach(r, readable, writable) {
      r.reader = r.parent ? readable.getReader({mode: 'byob'}) : readable.getReader();
      if (writable) {
        r.writer = writable.getWriter();
        r.writer.closed.catch(() => { r.writeFailed = true; });
      } else {
        r.writeFailed = true; // the server opened it to send only
      }
      r.state = r.openResult = 1;
      DuckWT.pull(r);
      DuckWT.notify(r);
    },

    // Streams the server opens wait until NextStream takes them.
    async take(r, streams, both) {
      const reader = streams.getReader();
      r.takers = [...(r.takers ?? []), reader];
      for (;;) {
        const {done, value} = await reader.read();
        if (done || r.closed) return;
        const child = DuckWT.record(r);
        if (!child) return;
        DuckWT.attach(child, both ? value.readable : value, both ? value.writable : null);
        r.arrived.push(child);
        while (r.arrived.length >= DuckWT.MaxArrived && !r.closed) await new Promise(resolve => { r.taken = resolve; });
      }
    },

    ended(r) {
      if (r.closed || r.state === -1) return;
      r.state = -1;
      if (!r.openResult) r.openResult = -1;
      if (r.openResult < 0 || !r.reader) r.terminal = -1;
      DuckWT.notify(r);
      if (!r.parent) {
        for (const child of r.children) DuckWT.ended(child);
        DuckWT.releaseSession(r);
      }
    },

    releaseSession(r) {
      if (!r.alive) return;
      r.alive = false;
      // A scheduled callback checks for program exit after its keepalive pops.
      safeSetTimeout(() => {}, 0);
      {{{ runtimeKeepalivePop() }}}
    },

    close(r) {
      if (!r || r.closed) return;
      r.closed = true;
      DuckWT.records.delete(r.id);
      if (r.parent) r.parent.children.delete(r);
      for (const child of r.children) DuckWT.close(child);
      r.input = null;
      r.datagrams = [];
      r.taken?.();
      DuckWT.drop(r, 0);
      DuckWT.drop(r, 1);
      if (r.reader) r.reader.cancel().catch(() => {});
      if (r.writer && !r.finishing) r.writer.abort().catch(() => {});
      if (!r.parent) {
        for (const reader of r.takers ?? []) reader.cancel().catch(() => {});
        r.transport.close();
        DuckWT.releaseSession(r);
      }
    },

    connect(url, options) {
      let transport;
      try { transport = new WebTransport(url, {requireUnreliable: true, ...options}); }
      catch { return 0; }
      const r = DuckWT.record(null);
      if (!r) { transport.closed.catch(() => {}); transport.ready.catch(() => {}); transport.close(); return 0; }
      r.transport = transport;
      r.alive = true;
      {{{ runtimeKeepalivePush() }}}
      transport.ready.then(() => {
        if (r.closed || r.state !== 0) return;
        const datagrams = transport.datagrams;
        // Browsers queue one datagram each way by default. A write then waits
        // for the page's next idle moment, which is once a frame in a busy
        // game: at 20 fps, 20 packets a second, and the rest pile up.
        try {
          datagrams.outgoingHighWaterMark = DuckWT.MaxSending;
          datagrams.incomingHighWaterMark = DuckWT.MaxDatagrams;
        } catch { /* one at a time, then */ }
        DuckWT.attach(r, datagrams.readable, datagrams.writable ?? datagrams.createWritable());
        DuckWT.take(r, transport.incomingBidirectionalStreams, true).catch(() => {});
        DuckWT.take(r, transport.incomingUnidirectionalStreams, false).catch(() => {});
      }).catch(() => DuckWT.ended(r));
      transport.closed.then(() => DuckWT.ended(r), () => DuckWT.ended(r));
      return r.id;
    },
  },

  duck_wt_connect__deps: ['$DuckWT'],
  duck_wt_connect__sig: 'ip',
  duck_wt_connect: (url) => DuckWT.connect(UTF16ToString(url), {}),

  // Only to a server whose certificate has this SHA-256, in hexadecimal.
  duck_wt_connect_pinned__deps: ['$DuckWT'],
  duck_wt_connect_pinned__sig: 'ipp',
  duck_wt_connect_pinned: (url, hash) => {
    const digits = UTF16ToString(hash).replaceAll(':', '');
    if (!/^[0-9a-fA-F]{64}$/.test(digits)) return 0;
    const value = Uint8Array.from(digits.match(/../g), pair => parseInt(pair, 16));
    return DuckWT.connect(UTF16ToString(url), {serverCertificateHashes: [{algorithm: 'sha-256', value}]});
  },

  // A page is never a server.
  duck_wt_accept__sig: 'ii',
  duck_wt_accept: (session) => 0,

  duck_wt_next__deps: ['$DuckWT'],
  duck_wt_next__sig: 'ii',
  duck_wt_next: (id) => {
    const r = DuckWT.records.get(id);
    const child = r?.arrived.shift();
    if (!child) return 0;
    r.taken?.();
    return child.id;
  },

  duck_wt_open__deps: ['$DuckWT'],
  duck_wt_open: (id) => {
    const parent = DuckWT.records.get(id);
    if (!parent || parent.parent || parent.state < 0) return 0;
    const r = DuckWT.record(parent);
    if (!r) return 0;
    parent.transport.ready.then(async () => {
      if (r.closed || r.state < 0) return;
      const stream = await parent.transport.createBidirectionalStream();
      if (r.closed || r.state < 0) {
        stream.readable.cancel().catch(() => {});
        stream.writable.abort().catch(() => {});
      } else DuckWT.attach(r, stream.readable, stream.writable);
    }).catch(() => DuckWT.ended(r));
    return r.id;
  },

  duck_wt_status__deps: ['$DuckWT'],
  duck_wt_status: (id) => DuckWT.records.get(id)?.state ?? -1,
  duck_wt_close__deps: ['$DuckWT'],
  duck_wt_close: (id) => DuckWT.close(DuckWT.records.get(id)),
  duck_wt_limit__deps: ['$DuckWT'],
  duck_wt_limit: (id) => {
    const r = DuckWT.records.get(id);
    return r && r.state === 1 && !r.parent ? Math.min(65535, r.transport.datagrams.maxDatagramSize) : 0;
  },

  duck_wt_scratch__sig: 'pi',
  duck_wt_scratch__deps: ['malloc'],
  duck_wt_scratch: (size) => _malloc(Math.max(1, size)),
  duck_wt_release__sig: 'vp',
  duck_wt_release__deps: ['free'],
  duck_wt_release: (ptr) => _free(ptr),

  duck_wt_transfer__deps: ['$DuckWT'],
  duck_wt_transfer__sig: 'iipii',
  duck_wt_transfer: (id, ptr, size, writing) => {
    const r = DuckWT.records.get(id);
    if (!r || size < 0) return -1;
    if (!writing) {
      if (r.registered[1]) return -1;
      const input = DuckWT.front(r);
      if (input === null) return r.terminal ?? -2;
      const available = input.length - r.offset;
      if (!r.parent && size < available) { DuckWT.consume(r, available); return -3; }
      const count = Math.min(available, size);
      HEAPU8.set(input.subarray(r.offset, r.offset + count), ptr);
      DuckWT.consume(r, count);
      return count;
    }
    if (r.state < 0 || r.writeFailed || r.finishing) return -1;
    if (!r.writer || r.sending >= (r.parent ? 1 : DuckWT.MaxSending)) return -2;
    if (!r.parent && size > r.transport.datagrams.maxDatagramSize) return -3;
    r.sending++;
    r.writer.write(HEAPU8.slice(ptr, ptr + size)).then(
      () => { r.sending--; },
      () => { r.sending--; r.writeFailed = true; }
    );
    return size;
  },

  duck_wt_finish__deps: ['$DuckWT'],
  duck_wt_finish: (id) => {
    const r = DuckWT.records.get(id);
    if (!r?.parent || !r.writer || r.state !== 1 || r.writeFailed || r.finishing) return 0;
    r.finishing = true;
    r.writer.close().catch(() => { r.writeFailed = true; });
    return 1;
  },

  duck_wt_watch__deps: ['$DuckWT'],
  duck_wt_watch__sig: 'iiipppp',
  duck_wt_watch: (id, kind, source, store, dispatch, drop) => {
    const r = DuckWT.records.get(id);
    if (!r || r.registered[kind]) return 0;
    // DuckWebHandler has two managed func fields. Duck copies and drops them.
    const context = _calloc(2, {{{ POINTER_SIZE }}});
    if (!context) return 0;
    {{{ makeDynCall('vpp', 'store') }}}(context, source);
    // A remote session close can precede the last readable-stream callback.
    // Keep Wasm callable until this particular registration has been dropped.
    {{{ runtimeKeepalivePush() }}}
    r.watch[kind] = {context, dispatch, drop};
    r.registered[kind] = true;
    DuckWT.notify(r);
    return 1;
  },
});
