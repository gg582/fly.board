var LOGO_CACHE = 'logo-cache-v6';
var TASFA_MEDIA_CACHE = 'tasfa-media-cache-v2';
var STATIC_CACHE = 'fly-static-v9';
var CDN_CACHE = 'fly-cdn-v3';
var PRECACHE = 'fly-precache-v11';
var LOGO_MAX_AGE = 3600000; // 1 hour in milliseconds
var STATIC_MAX_AGE = 7 * 24 * 60 * 60 * 1000; // 7 days (immutable hashed assets)
var CDN_MAX_AGE = 30 * 24 * 60 * 60 * 1000; // 30 days (versioned CDN URLs)
var tasfaSessions = {};
/* Client-scoped, memory-only access tokens supplied by jwt.js. They are never
   written to Cache Storage and vanish when this worker is stopped. */
var clientAuthTokens = {};
var AUTH_TOKEN_MAX_AGE = 12 * 60 * 60 * 1000;

/* Assets to prefetch on SW install so repeat navigations never hit the network
   for the shell JS/CSS, fonts, and the theme config. */
var PRECACHE_URLS = [
    '/assets/js/jwt.js',
    '/assets/js/layout.js?v=2',
    '/assets/js/katex-render.js?v=11',
    /* tasfa-download.js is intentionally not precached: pages include it only
       when they actually render TASFA media/downloads. */
    '/assets/css/google-fonts.css?v=2',
    '/assets/css/pretendard.css',
    '/assets/css/d2coding.css',
    '/themes.json'
];

/* Progressive video streaming streams managed by the Service Worker */
var tasfaStreams = {};

function tasfaSessionKeys(rawUrl) {
    var keys = [];
    try {
        var parsed = new URL(rawUrl, self.location.origin);
        keys.push(parsed.origin + parsed.pathname);
        keys.push(parsed.pathname);
    } catch (e) {
        if (rawUrl) keys.push(String(rawUrl).split(/[?#]/)[0]);
    }
    if (rawUrl) keys.push(rawUrl);
    return keys;
}

function rememberTasfaSession(rawUrl, session) {
    tasfaSessionKeys(rawUrl).forEach(function(key) {
        if (key) tasfaSessions[key] = session;
    });
}

function lookupTasfaSession(rawUrl) {
    var keys = tasfaSessionKeys(rawUrl);
    for (var i = 0; i < keys.length; i++) {
        if (tasfaSessions[keys[i]]) return tasfaSessions[keys[i]];
    }
    return null;
}

function requestWithClientAuth(request, clientId) {
    var entry = clientId && clientAuthTokens[clientId];
    if (!entry || !entry.token || Date.now() - entry.receivedAt > AUTH_TOKEN_MAX_AGE ||
        request.headers.get('Authorization')) {
        return request;
    }
    var headers = new Headers(request.headers);
    headers.set('Authorization', 'Bearer ' + entry.token);
    return new Request(request, { headers: headers });
}

function waitForSession(rawUrl, timeoutMs) {
    return new Promise(function(resolve) {
        var start = Date.now();
        function check() {
            var session = lookupTasfaSession(rawUrl);
            if (session) {
                resolve(session);
                return;
            }
            if (Date.now() - start > timeoutMs) {
                resolve(null);
                return;
            }
            setTimeout(check, 50);
        }
        check();
    });
}

function wakeTasfaStreamReaders(entry) {
    var readers = entry.readers.slice();
    entry.readers.length = 0;
    readers.forEach(function(read) { read(); });
}

function tasfaStreamResponse(request, entry) {
    var headers = new Headers();
    headers.set('Content-Type', entry.headers.contentType || 'application/octet-stream');
    headers.set('Cache-Control', 'no-store');
    var totalLength = entry.totalLength;
    var start = 0;
    var end = totalLength > 0 ? totalLength - 1 : Number.MAX_SAFE_INTEGER;
    var status = 200;
    var rangeHeader = request.headers.get('Range');
    var matched = false;

    if (rangeHeader && totalLength > 0) {
        var match = rangeHeader.trim().match(/^bytes=(\d+)-(\d+)?$/);
        if (match) {
            start = parseInt(match[1], 10);
            end = match[2] ? Math.min(parseInt(match[2], 10), totalLength - 1) : totalLength - 1;
            matched = true;
        } else {
            var suffixMatch = rangeHeader.trim().match(/^bytes=-(\d+)$/);
            if (suffixMatch) {
                var suffixLength = parseInt(suffixMatch[1], 10);
                if (suffixLength <= 0) {
                    return new Response('', { status: 416, headers: { 'Content-Range': 'bytes */' + totalLength } });
                }
                start = Math.max(0, totalLength - suffixLength);
                matched = true;
            }
        }
        if (matched) {
            if (start >= totalLength || end < start) {
                return new Response('', { status: 416, headers: { 'Content-Range': 'bytes */' + totalLength } });
            }
            status = 206;
            headers.set('Content-Range', 'bytes ' + start + '-' + end + '/' + totalLength);
        }
    }
    if (totalLength > 0) {
        headers.set('Content-Length', String(end - start + 1));
        headers.set('Accept-Ranges', 'bytes');
    }

    var position = start;
    var chunkIndex = 0;
    var cancelled = false;
    var stream = new ReadableStream({
        async pull(controller) {
            while (!cancelled) {
                if (position > end) {
                    controller.close();
                    return;
                }
                while (chunkIndex < entry.chunks.length && position >= entry.chunks[chunkIndex].end) {
                    chunkIndex++;
                }
                var chunk = entry.chunks[chunkIndex];
                if (chunk && position >= chunk.start && position < chunk.end) {
                    var amount = Math.min(chunk.end - position, end - position + 1);
                    var offset = position - chunk.start;
                    controller.enqueue(chunk.bytes.subarray(offset, offset + amount));
                    position += amount;
                    return;
                }
                if (entry.failed) {
                    controller.error(new Error('TASFA media transfer failed'));
                    return;
                }
                if (entry.closed) {
                    if (totalLength > 0 && position <= end) {
                        controller.error(new Error('TASFA stream ended before the requested range'));
                    } else {
                        controller.close();
                    }
                    return;
                }
                await new Promise(function(resolve) { entry.readers.push(resolve); });
            }
        },
        cancel: function() {
            cancelled = true;
            wakeTasfaStreamReaders(entry);
        }
    });
    return new Response(stream, { status: status, headers: headers });
}

self.addEventListener('message', function(event) {
    if (!event.data) return;

    if (event.data.type === 'AUTH_TOKEN') {
        var clientId = event.source && event.source.id;
        if (!clientId) return;
        if (typeof event.data.token === 'string' && event.data.token) {
            clientAuthTokens[clientId] = { token: event.data.token, receivedAt: Date.now() };
        } else {
            delete clientAuthTokens[clientId];
        }
    } else if (event.data.type === 'TASFA_SESSION') {
        rememberTasfaSession(event.data.url, {
            sessionId: event.data.sessionId,
            sessionToken: event.data.sessionToken,
            ultraFastConnection: !!event.data.ultraFastConnection
        });
    } else if (event.data.type === 'TASFA_STREAM_OPEN') {
        var streamId = event.data.streamId;
        var streamHeaders = event.data.headers || {};
        tasfaStreams[streamId] = {
            chunks: [],
            bufferedLength: 0,
            totalLength: Number(streamHeaders.contentLength || 0),
            closed: false,
            failed: false,
            readers: [],
            headers: streamHeaders
        };
        if (event.ports && event.ports[0]) {
            event.ports[0].postMessage({ type: 'TASFA_STREAM_READY', streamId: streamId });
        }
    } else if (event.data.type === 'TASFA_STREAM_CHUNK') {
        var entry = tasfaStreams[event.data.streamId];
        if (entry) {
            var chunk = event.data.chunk;
            var bytes = null;
            if (chunk instanceof ArrayBuffer) {
                bytes = new Uint8Array(chunk);
            } else if (ArrayBuffer.isView(chunk)) {
                bytes = new Uint8Array(chunk.buffer, chunk.byteOffset, chunk.byteLength);
            }
            if (bytes) {
                entry.chunks.push({
                    bytes: bytes,
                    start: entry.bufferedLength,
                    end: entry.bufferedLength + bytes.byteLength
                });
                entry.bufferedLength += bytes.byteLength;
                wakeTasfaStreamReaders(entry);
            }
        }
    } else if (event.data.type === 'TASFA_STREAM_CLOSE') {
        var entry = tasfaStreams[event.data.streamId];
        if (entry) {
            entry.closed = true;
            entry.failed = event.data.failed === true;
            wakeTasfaStreamReaders(entry);
        }
        var closeStreamId = event.data.streamId;
        setTimeout(function() {
            delete tasfaStreams[closeStreamId];
        }, 60000);
    }
});

self.addEventListener('install', function(e) {
    e.waitUntil(
        caches.open(PRECACHE).then(function(cache) {
            return cache.addAll(PRECACHE_URLS);
        }).then(function() {
            return self.skipWaiting();
        })
    );
});

self.addEventListener('activate', function(e) {
    var allowedCaches = [LOGO_CACHE, TASFA_MEDIA_CACHE, 'tasfa-small-files-v1', STATIC_CACHE, CDN_CACHE, PRECACHE];
    e.waitUntil(
        caches.keys().then(function(keys) {
            return Promise.all(keys.map(function(key) {
                if (allowedCaches.indexOf(key) === -1 || key.indexOf('navigation') !== -1) {
                    return caches.delete(key);
                }
            }));
        }).then(function() {
            return self.clients.claim();
        })
    );
});

function emptyPngResponse(status, statusText) {
    var png = new Uint8Array([0x89,0x50,0x4E,0x47,0x0D,0x0A,0x1A,0x0A,0x00,0x00,0x00,0x0D,0x49,0x48,0x44,0x52,0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x01,0x08,0x06,0x00,0x00,0x00,0x1F,0x15,0xC4,0x89,0x00,0x00,0x00,0x0A,0x49,0x44,0x41,0x54,0x78,0x9C,0x63,0x60,0x00,0x00,0x00,0x02,0x00,0x01,0x73,0x75,0x01,0x18,0x00,0x00,0x00,0x00,0x49,0x45,0x4E,0x44,0xAE,0x42,0x60,0x82]);
    return new Response(png, {
        status: status || 503,
        statusText: statusText || 'Service Unavailable',
        headers: { 'Content-Type': 'image/png', 'Cache-Control': 'no-store' }
    });
}

function isLogoUrl(url) {
    return url.startsWith(self.location.origin + '/assets/img/');
}

function handleRangeRequest(request, response) {
    var rangeHeader = request.headers.get('Range');
    if (!rangeHeader) {
        return response;
    }

    return response.blob().then(function(blob) {
        var total = blob.size;

        if (!response.ok) {
            return new Response(blob, {
                status: response.status,
                statusText: response.statusText,
                headers: response.headers
            });
        }

        var match = rangeHeader.trim().match(/^bytes=(\d+)-(\d+)?$/);
        if (!match) {
            var suffixMatch = rangeHeader.trim().match(/^bytes=-(\d+)$/);
            if (suffixMatch) {
                var suffixLen = parseInt(suffixMatch[1], 10);
                if (suffixLen <= 0) {
                    return new Response('', {
                        status: 416,
                        headers: { 'Content-Range': 'bytes */' + total }
                    });
                }
                var suffixStart = Math.max(0, total - suffixLen);
                var suffixBlob = blob.slice(suffixStart, total);
                var suffixHeaders = new Headers(response.headers);
                suffixHeaders.set('Content-Range', 'bytes ' + suffixStart + '-' + (total - 1) + '/' + total);
                suffixHeaders.set('Content-Length', suffixBlob.size.toString());
                suffixHeaders.set('Accept-Ranges', 'bytes');
                return new Response(suffixBlob, {
                    status: 206,
                    statusText: 'Partial Content',
                    headers: suffixHeaders
                });
            }
            /* Multi-range or unsupported syntax: return the full resource
               rather than fabricating a malformed 206 response. */
            return new Response(blob, {
                status: 200,
                headers: response.headers
            });
        }

        var start = parseInt(match[1], 10);
        var end = match[2] ? parseInt(match[2], 10) : total - 1;
        if (end >= total) {
            end = total - 1;
        }

        if (start >= total) {
            return new Response('', {
                status: 416,
                headers: {
                    'Content-Range': 'bytes */' + total
                }
            });
        }

        var slicedBlob = blob.slice(start, end + 1);
        var headers = new Headers(response.headers);
        headers.set('Content-Range', 'bytes ' + start + '-' + end + '/' + total);
        headers.set('Content-Length', slicedBlob.size.toString());
        headers.set('Accept-Ranges', 'bytes');

        return new Response(slicedBlob, {
            status: 206,
            statusText: 'Partial Content',
            headers: headers
        });
    });
}

function isFirefox() {
    try {
        return /Firefox\//i.test(self.navigator.userAgent || '');
    } catch (e) {
        return false;
    }
}

function isCdnUrl(url) {
    return url.startsWith('https://fonts.googleapis.com') ||
           url.startsWith('https://fonts.gstatic.com') ||
           url.startsWith('https://cdn.jsdelivr.net') ||
           url.startsWith('https://cdnjs.cloudflare.com') ||
           url.startsWith('https://cdn.plyr.io');
}

function shouldSkipCaching(response) {
    if (!response || !response.ok) return true;
    var cc = response.headers.get('Cache-Control') || '';
    if (cc.indexOf('no-store') !== -1) return true;
    if (cc.indexOf('no-cache') !== -1) return true;
    if (cc.indexOf('must-revalidate') !== -1) return true;
    if (cc.indexOf('private') !== -1) return true;
    return false;
}

function fetchAndCache(request, cacheName, maxAge, fetchOptions) {
    fetchOptions = fetchOptions || {};
    return fetchWithRetry(request, fetchOptions).then(function(response) {
        if (!shouldSkipCaching(response)) {
            var cloned = response.clone();
            caches.open(cacheName).then(function(cache) {
                var headers = new Headers(cloned.headers);
                headers.set('x-sw-fetched', Date.now().toString());
                headers.set('x-sw-max-age', maxAge.toString());
                // Remove encoding/length that may mismatch the stored blob.
                headers.delete('content-encoding');
                cloned.blob().then(function(blob) {
                    headers.set('content-length', blob.size.toString());
                    cache.put(request, new Response(blob, {
                        status: cloned.status,
                        statusText: cloned.statusText,
                        headers: headers
                    }));
                });
            });
        }
        return response;
    });
}

function cachedOrFetch(request, cacheName, maxAge, fetchOptions) {
    return caches.open(cacheName).then(function(cache) {
        return cache.match(request).then(function(cachedResponse) {
            var now = Date.now();
            if (cachedResponse) {
                var fetched = cachedResponse.headers.get('x-sw-fetched');
                var age = fetched ? (now - parseInt(fetched, 10)) : Infinity;
                if (age < maxAge) {
                    return cachedResponse;
                }
            }
            return fetchAndCache(request, cacheName, maxAge, fetchOptions).catch(function(err) {
                if (cachedResponse) return cachedResponse;
                throw err;
            });
        });
    });
}

function fetchWithRetry(request, options) {
    options = options || {};
    var maxRetries = options.maxRetries || 12;
    // KR<->NG worst-case: measured RTT up to 4000 ms; TCP+TLS reconnect ~12 s.
    // First retry must land after at least one full reconnect cycle, so
    // baseline delay is 5 s.  Subsequent retries back off up to 90 s.
    var baseDelay = options.baseDelay || 5000;
    var maxDelay = options.maxDelay || 90000;
    var retries = 0;
    var triedFirefoxFallback = false;

    function delay() {
        var exp = Math.min(retries, 4);
        var d = Math.min(baseDelay * Math.pow(1.5, exp), maxDelay);
        d += Math.floor(Math.random() * 100);
        return new Promise(function(resolve) { setTimeout(resolve, d); });
    }

    function doFetch(req) {
        return fetch(req, { credentials: 'same-origin' }).then(function(response) {
            // Only retry on server-side errors. 4xx client errors should not be retried.
            if (response.status >= 500 && retries < maxRetries) {
                retries++;
                return delay().then(attempt);
            }
            return response;
        });
    }

    function attempt() {
        return doFetch(request).catch(function(err) {
            // Firefox HTTP/2 and HTTP/3 connections occasionally fail with
            // NS_ERROR_NET_RESET / NS_ERROR_NET_TIMEOUT / NS_ERROR_PARTIAL_TRANSFER.
            // A single cache-busting, no-store retry forces a fresh connection
            // and often recovers without waiting through the full backoff loop.
            if (!triedFirefoxFallback && options.firefoxFallback && isFirefox()) {
                triedFirefoxFallback = true;
                try {
                    var url = new URL(request.url);
                    url.searchParams.set('_ffcb', Date.now().toString());
                    var ffReq = new Request(url.href, {
                        method: request.method,
                        headers: request.headers,
                        mode: request.mode,
                        credentials: request.credentials,
                        cache: 'no-store'
                    });
                    return doFetch(ffReq).catch(function() {
                        // Fallback also failed; continue normal retry loop.
                        if (retries < maxRetries) {
                            retries++;
                            return delay().then(attempt);
                        }
                        throw err;
                    });
                } catch (e) {}
            }
            // Network errors (ERR_CONNECTION_RESET, ERR_CONNECTION_REFUSED,
            // ERR_NETWORK_CHANGED, etc.) - always retry with backoff.
            if (retries < maxRetries) {
                retries++;
                return delay().then(attempt);
            }
            throw err;
        });
    }

    return attempt();
}

self.addEventListener('fetch', function(event) {
    try {
        var url = event.request.url;
        // Don't intercept cross-origin requests (multi-port)
        if (new URL(url).origin !== self.location.origin) return;

        // Bypass SW interception for auth routes, comments, chunk transfers, handshakes, uploads,
        // and requests with query credentials.
        if (event.request.method !== 'GET' ||
            url.includes('/login') ||
            url.includes('/register') ||
            url.includes('/logout') ||
            url.includes('/comment/') ||
            url.includes('/account/') ||
            url.includes('/chunk/') ||
            url.includes('/handshake') ||
            url.includes('/file/upload') ||
            url.includes('tasfa_fallback=1') ||
            url.includes('session_id=')) {
            return;
        }

        if (url.indexOf(self.location.origin + '/file/download/') === 0 && event.request.method === 'GET') {
            event.respondWith(
                waitForSession(url, 2000).then(function(session) {
                    if (session) {
                        var headers = new Headers(event.request.headers);
                        headers.set('X-TASFA-Session-ID', session.sessionId);
                        headers.set('X-TASFA-Session-Token', session.sessionToken);
                        return fetch(new Request(event.request, { headers: headers })).then(function(response) {
                            if (event.request.headers.get('Range')) {
                                if (response.status === 206) return response;
                                if (session.ultraFastConnection) return response;
                                return handleRangeRequest(event.request, response);
                            }
                            return response;
                        });
                    }
                    return fetch(event.request);
                })
            );
            return;
        }

    if (url.indexOf(self.location.origin + '/__tasfa_media__/') === 0 && event.request.method === 'GET') {
        event.respondWith(
            caches.open(TASFA_MEDIA_CACHE).then(function(cache) {
                return cache.match(event.request).then(function(response) {
                    if (!response) {
                        return fetch(event.request, { credentials: 'same-origin' });
                    }
                    return handleRangeRequest(event.request, response);
                });
            })
        );
        return;
    }

    /* Standard page navigations rely on native browser cookie handling, but
     * a broken/reused keep-alive connection can drop the Cookie header and
     * the user appears logged out.  When this client has synced its access
     * token, retry the navigation through the SW with an Authorization
     * bearer header as the second credential path (the server accepts both;
     * cookie-less requests are the ones that need it).
     *
     * Even without a synced token, we intercept navigations so that
     * fetchWithRetry can transparently recover from transient QUIC/H3
     * connection failures (NS_ERROR_NET_RESET, etc.) that otherwise
     * surface as status-0 blank pages in Firefox. */
    if (event.request.mode === 'navigate') {
        var navRequest = requestWithClientAuth(event.request, event.clientId);
        event.respondWith(
            fetchWithRetry(navRequest, { maxRetries: 3, baseDelay: 500, maxDelay: 5000, firefoxFallback: true })
                .catch(function() { return fetch(event.request); })
        );
        return;
    }

    /* Cache CDN fonts, styles and scripts aggressively. High-RTT links suffer
     * most on these cross-origin resources because they are fetched on every
     * cold navigation. */
    if (isCdnUrl(url) && event.request.method === 'GET' && !event.request.headers.get('Range')) {
        event.respondWith(
            cachedOrFetch(event.request, CDN_CACHE, CDN_MAX_AGE).catch(function(err) {
                if (typeof console !== 'undefined' && console.warn) console.warn('[SW] CDN fetch failed:', url, err);
                throw err;
            })
        );
        return;
    }

    if (url.indexOf(self.location.origin + '/__tasfa_stream__/') === 0 && event.request.method === 'GET') {
        var pathParts = new URL(url).pathname.split('/');
        var streamId = pathParts[pathParts.length - 1];
        var entry = tasfaStreams[streamId];
        if (entry) {
            event.respondWith(tasfaStreamResponse(event.request, entry));
        } else {
            event.respondWith(
                caches.open(TASFA_MEDIA_CACHE).then(function(cache) {
                    return cache.match(event.request);
                }).then(function(response) {
                    if (response) return handleRangeRequest(event.request, response);
                    return new Response('', {
                        status: 204,
                        headers: { 'Cache-Control': 'no-store' }
                    });
                }).catch(function() {
                    return new Response('', {
                        status: 204,
                        headers: { 'Cache-Control': 'no-store' }
                    });
                })
            );
        }
        return;
    }

    function withoutCsp(response) {
        var headers = new Headers(response.headers);
        headers.delete('content-security-policy');
        return new Response(response.body, {
            status: response.status,
            statusText: response.statusText,
            headers: headers
        });
    }

    // Logo and favicon caching (cache-first with 24h TTL)
    if ((event.request.destination === 'image' || url.includes('favicon')) && (isLogoUrl(url) || url.includes('favicon'))) {
        event.respondWith(
            caches.open(LOGO_CACHE).then(function(cache) {
                return cache.match(event.request).then(function(cachedResponse) {
                    var now = Date.now();
                    if (cachedResponse && cachedResponse.ok) {
                        var fetched = cachedResponse.headers.get('x-sw-fetched');
                        if (fetched && (now - parseInt(fetched, 10)) < LOGO_MAX_AGE) {
                            return withoutCsp(cachedResponse);
                        }
                    }
                    return fetchWithRetry(event.request, { maxRetries: 3, baseDelay: 150, firefoxFallback: true }).then(function(networkResponse) {
                        if (!networkResponse.ok) {
                            return cachedResponse && cachedResponse.ok ? withoutCsp(cachedResponse) : networkResponse;
                        }
                        // Use blob() for Firefox compatibility when reconstructing Response.
                        // IMPORTANT: strip Content-Length from the stored/served headers so
                        // Firefox does not see a mismatch between the declared length (which
                        // may reflect the compressed network body) and the decompressed blob.
                        // A mismatch triggers NS_ERROR_NET_PARTIAL_TRANSFER in Firefox.
                        return networkResponse.blob().then(function(blob) {
                            var storeHeaders = new Headers(networkResponse.headers);
                            storeHeaders.set('x-sw-fetched', now.toString());
                            storeHeaders.delete('content-length');  /* avoid FF partial-transfer */
                            storeHeaders.delete('content-encoding'); /* blob is already decoded */
                            var modified = new Response(blob, {
                                status: networkResponse.status,
                                statusText: networkResponse.statusText,
                                headers: storeHeaders
                            });
                            cache.put(event.request, modified);
                            /* Serve response: set Content-Length to actual blob byte size
                               so the browser never receives fewer bytes than advertised. */
                            var serveHeaders = new Headers(networkResponse.headers);
                            serveHeaders.delete('content-security-policy');
                            serveHeaders.delete('content-encoding');
                            serveHeaders.set('content-length', String(blob.size));
                            return new Response(blob, {
                                status: networkResponse.status,
                                statusText: networkResponse.statusText,
                                headers: serveHeaders
                            });
                        });
                    }).catch(function(err) {
                        if (cachedResponse && cachedResponse.ok) {
                            return withoutCsp(cachedResponse);
                        }
                        // Firefox logs MIME/decoding mismatches for text/plain
                        // image responses. Return a valid 1x1 transparent PNG so
                        // the browser shows a clean broken-image placeholder.
                        return emptyPngResponse(503, 'Service Unavailable');
                    });
                });
            })
        );
        return;
    }

    var isTasfa = url.includes('/tasfa/') || url.includes('/file/upload') || url.includes('/file/download');
    /* Direct image assets (e.g. thumbnails, profile pictures, static images)
       are not TASFA endpoints, but under heavy photo posts they suffer from
       the same transient connection resets. Intercept all /assets/ images so
       fetchWithRetry can recover short read/connection errors. */
    var isDirectImageAsset = event.request.destination === 'image' && url.includes('/assets/');
    /* Static JS/CSS under /assets/ (e.g. tasfa-download.js, copy.js, katex-render.js)
       and the themes.json config fetch share the same high-RTT failure mode:
       the first TCP attempt races against a server-side idle timeout and gets
       refused.  Intercept them so fetchWithRetry can transparently recover. */
    var isStaticScript = (event.request.destination === 'script' || event.request.destination === 'style') && url.includes('/assets/');
    var isThemesFetch = url === self.location.origin + '/themes.json';
    if ((!isTasfa && !isDirectImageAsset && !isStaticScript && !isThemesFetch) || event.request.method !== 'GET') return;
    if (event.request.headers.get('Range') || event.request.destination === 'video' || event.request.destination === 'audio') return;
    /* Cache same-origin static assets. On high-RTT links this avoids a full
     * round trip for JS/CSS/images that rarely change. Stale responses are
     * still served from cache when the network is down. */
    event.respondWith(
        cachedOrFetch(event.request, STATIC_CACHE, STATIC_MAX_AGE, { maxRetries: 5, baseDelay: 200, firefoxFallback: true }).catch(function(err) {
            if (isDirectImageAsset) {
                /* For image assets, returning JSON causes Firefox to report a
                   decoding/error mismatch. Return a valid 1x1 transparent PNG so
                   the browser shows a clean broken-image placeholder. */
                return emptyPngResponse(503, 'Service Unavailable');
            }
            if (isStaticScript) {
                /* Return an empty script body so the browser does not block on a
                   parse error, and so that layout.js error-event retry logic can
                   still fire a second attempt if needed. */
                return new Response('/* SW: fetch failed after retries */', {
                    status: 503,
                    headers: {'Content-Type': 'application/javascript; charset=utf-8', 'Cache-Control': 'no-store'}
                });
            }
            return new Response(JSON.stringify({ok:false, error:'network', retry:true}), {
                status: 503,
                headers: {'Content-Type':'application/json'}
            });
        })
    );
    } catch (e) {
        // Never let a service-worker exception break a page request.
        if (typeof console !== 'undefined' && console.error) console.error('[SW] fetch handler error:', e);
    }
});
