'use strict';

const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');

const listeners = {};
const timers = [];
const stored = new Map();
const cache = {
    match: async request => {
        const key = typeof request === 'string' ? request : request.url;
        const response = stored.get(key);
        return response ? response.clone() : undefined;
    },
    put: async (request, response) => {
        const key = typeof request === 'string' ? request : request.url;
        stored.set(key, response);
    }
};
const self = {
    location: { origin: 'https://blog.test' },
    addEventListener: (type, listener) => { listeners[type] = listener; },
    clients: { claim: async () => {} },
    skipWaiting: async () => {}
};
vm.runInNewContext(fs.readFileSync('public/sw.js', 'utf8'), {
    self,
    caches: { open: async () => cache },
    URL,
    Request,
    Response,
    Headers,
    Blob,
    ReadableStream,
    Uint8Array,
    ArrayBuffer,
    setTimeout: (callback, milliseconds) => {
        timers.push({ callback, milliseconds });
        return timers.length;
    },
    clearTimeout: () => {},
    fetch: async () => { throw new Error('unexpected network fetch'); },
    console
});

function message(data, ports = []) {
    listeners.message({ data, ports });
}

async function mediaRequest(range) {
    const request = new Request('https://blog.test/__tasfa_stream__/stream-test', {
        headers: range ? { Range: range } : undefined
    });
    let pending;
    listeners.fetch({
        request,
        respondWith: value => { pending = Promise.resolve(value); }
    });
    assert(pending, 'stream request must be handled');
    return pending;
}

(async () => {
    let ready = false;
    message({
        type: 'TASFA_STREAM_OPEN',
        streamId: 'stream-test',
        headers: { contentType: 'video/mp4', contentLength: '8' }
    }, [{ postMessage: () => { ready = true; } }]);
    assert.equal(ready, true);

    message({ type: 'TASFA_STREAM_CHUNK', streamId: 'stream-test', chunk: new Uint8Array([0, 1, 2, 3]).buffer });
    message({ type: 'TASFA_STREAM_CHUNK', streamId: 'stream-test', chunk: new Uint8Array([4, 5, 6, 7]).buffer });

    const first = await mediaRequest('bytes=0-');
    assert.equal(first.status, 206);
    const reader = first.body.getReader();
    const firstRead = await reader.read();
    assert.deepEqual(Array.from(firstRead.value), [0, 1, 2, 3]);
    await reader.cancel();

    const second = await mediaRequest('bytes=2-5');
    assert.equal(second.status, 206);
    assert.equal(second.headers.get('Content-Range'), 'bytes 2-5/8');
    assert.deepEqual(Array.from(new Uint8Array(await second.arrayBuffer())), [2, 3, 4, 5]);

    const replay = await mediaRequest('bytes=0-');
    assert.deepEqual(Array.from(new Uint8Array(await replay.arrayBuffer())), [0, 1, 2, 3, 4, 5, 6, 7]);

    stored.set('https://blog.test/__tasfa_stream__/stream-test', new Response(new Uint8Array([0, 1, 2, 3, 4, 5, 6, 7]), {
        headers: { 'Content-Type': 'video/mp4', 'Cache-Control': 'no-store' }
    }));
    message({ type: 'TASFA_STREAM_CLOSE', streamId: 'stream-test' });

    const afterClose = await mediaRequest('bytes=6-');
    assert.equal(afterClose.status, 206);
    assert.deepEqual(Array.from(new Uint8Array(await afterClose.arrayBuffer())), [6, 7]);

    for (const timer of timers.splice(0)) {
        if (timer.milliseconds === 60000) timer.callback();
    }
    const fromCache = await mediaRequest('bytes=1-3');
    assert.equal(fromCache.status, 206);
    assert.equal(fromCache.headers.get('Content-Range'), 'bytes 1-3/8');
    assert.deepEqual(Array.from(new Uint8Array(await fromCache.arrayBuffer())), [1, 2, 3]);

    console.log('TASFA Service Worker stream replay tests passed');
})().catch(error => {
    console.error(error);
    process.exitCode = 1;
});
