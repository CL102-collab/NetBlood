// Browser network I/O lives on the page thread so events can arrive while
// the game worker is running a synchronous engine loop.
addToLibrary({
    $NBNet__deps: ['$UTF8ToString'],
    $NBNet__postset: 'NBNet.sockets = new Map(); NBNet.requests = new Map();',
    $NBNet: {
        maxFrame: 4096 + 7,
        maxQueue: 1024 * 1024,
        header: 7,
        nextRequest: 1,
        selected: null,

        config() {
            return Module['netbloodNetwork'] || {};
        },

        apiURL(path) {
            const settings = NBNet.config();
            const url = new URL(path, settings.baseURL || location.href);
            url.searchParams.set('game', settings.game || 'blood');
            return url;
        },

        websocketURL(value) {
            try {
                const url = new URL(value);
                if (url.username || url.password || url.hash) return null;
                if (url.protocol === 'wss:' || (url.protocol === 'ws:' && location.protocol === 'http:'))
                    return url.href;
            } catch {
                // Invalid or unavailable WebSocket endpoints cannot be selected.
            }
            return null;
        },

        endpoint(bytes, offset) {
            const ip = Array.from(bytes.subarray(offset, offset + 4)).join('.');
            const port = bytes[offset + 4] * 256 + bytes[offset + 5];
            return ip + ':' + port;
        },

        validIPv4Endpoint(entry) {
            if (typeof entry?.address !== 'string' || !Number.isInteger(entry.port) ||
                entry.port < 1 || entry.port > 65535) return false;
            const ip = entry.address.split('.');
            return ip.length === 4 && ip.every(octet => /^(?:0|[1-9]\d{0,2})$/.test(octet) && Number(octet) <= 255);
        },

        writeIPv4Endpoint(endpoint, address) {
            HEAPU8.set(endpoint.address.split('.').map(Number), address);
            HEAPU8[address + 4] = endpoint.port >> 8;
            HEAPU8[address + 5] = endpoint.port & 255;
        },

        publishHost(state) {
            if (!state.host || !state.bound || !state.room || state.published === state.room) return;
            state.published = state.room;
            NBNet.config().onHosted?.({
                ...state.room,
                address: Array.from(state.bound.subarray(0, 4)).join('.'),
                port: state.bound[4] * 256 + state.bound[5],
            });
        },

        close(state) {
            clearTimeout(state.timer);
            if (state.failed) return;
            state.failed = true;
            state.abort?.abort();
            state.direct?.close();
            state.pending.length = 0;
            state.pendingBytes = 0;
            state.ws?.close();
            if (state.published) NBNet.config().onHosted?.(null);
        },

        enqueue(state, frame) {
            if (state.failed || !state.bound || state.incomingBytes + frame.length > NBNet.maxQueue) return;
            state.incoming.push(frame);
            state.incomingBytes += frame.length;
        },

        send(state, frame) {
            if (state.direct) return state.direct.send(frame.subarray(NBNet.header));
            if (state.ws.bufferedAmount + frame.length > NBNet.maxQueue) return false;
            // WebSocket.send cannot use a SharedArrayBuffer view.
            state.ws.send(frame.slice());
            return true;
        },

        bound(state, endpoint) {
            state.bound = endpoint;
            clearTimeout(state.timer);
            NBNet.publishHost(state);
            for (const packet of state.pending) NBNet.send(state, packet);
            state.pending.length = 0;
            state.pendingBytes = 0;
        },

        openDirect(state, target, fallback) {
            const config = NBNet.config();
            if (typeof config.connectNative !== 'function') return NBNet.openSocket(state, fallback);
            const abort = new AbortController();
            state.abort = abort;
            config.connectNative(target, abort.signal).then(connection => {
                if (state.failed) {
                    connection.close();
                    return;
                }
                state.direct = connection;
                connection.onclose = () => NBNet.close(state);
                connection.onmessage = bytes => {
                    if (!bytes.length || bytes.length + NBNet.header > NBNet.maxFrame) return;
                    const frame = new Uint8Array(NBNet.header + bytes.length);
                    frame[0] = 1;
                    frame.set(state.peer, 1);
                    frame.set(bytes, NBNet.header);
                    NBNet.enqueue(state, frame);
                };
                // ENet uses this marker to find out when the virtual UDP socket
                // can send packets. The actual connection uses a browser port.
                NBNet.bound(state, state.peer);
            }).catch(error => {
                if (state.failed || NBNet.openSocket(state, fallback)) return;
                console.warn('Could not connect to the native NetBlood server.', error);
                NBNet.close(state);
            });
            return true;
        },

        openSocket(state, value) {
            const url = NBNet.websocketURL(value);
            if (!url) return false;
            try {
                state.ws = new WebSocket(url);
            } catch {
                return false;
            }
            state.ws.binaryType = 'arraybuffer';
            state.timer = setTimeout(() => NBNet.close(state), 5000);
            state.ws.onclose = () => NBNet.close(state);
            state.ws.onerror = () => NBNet.close(state);
            state.ws.onmessage = event => {
                if (state.failed) return;
                if (typeof event.data === 'string') {
                    if (!state.host || event.data.length > 4096) return;
                    try {
                        const info = JSON.parse(event.data);
                        const joinURL = NBNet.websocketURL(info.joinURL);
                        const {room, localEndpoint, publicEndpoint} = info;
                        if (!joinURL || typeof room !== 'string') return;
                        if (localEndpoint !== undefined && !NBNet.validIPv4Endpoint(localEndpoint)) return;
                        if (publicEndpoint != null && !NBNet.validIPv4Endpoint(publicEndpoint)) return;

                        const previous = state.room;
                        if (previous) {
                            if (previous.room !== room || previous.joinURL !== joinURL) return;
                            if (previous.localEndpoint?.address === localEndpoint?.address &&
                                previous.localEndpoint?.port === localEndpoint?.port &&
                                previous.publicEndpoint?.address === publicEndpoint?.address &&
                                previous.publicEndpoint?.port === publicEndpoint?.port) return;
                        }

                        // The bridge's publication role is fixed when the room opens.
                        if (!previous) state.gameSpy = info.gameSpy === true;
                        state.room = {room, joinURL};
                        if (localEndpoint !== undefined) state.room.localEndpoint = localEndpoint;
                        if (publicEndpoint !== undefined) state.room.publicEndpoint = publicEndpoint;
                    } catch {
                        return;
                    }
                    NBNet.publishHost(state);
                    return;
                }

                const frame = new Uint8Array(event.data);
                if (frame.length < NBNet.header || frame.length > NBNet.maxFrame) return;
                if (frame[0] === 2 && frame.length === NBNet.header && !state.bound) {
                    if (frame[5] === 0 && frame[6] === 0) return;
                    NBNet.bound(state, frame.subarray(1));
                    return;
                }
                if (frame[0] !== 1 || frame.length === NBNet.header) return;

                // A fixed WebSocket only represents one game peer. Its actual
                // UDP endpoint on the server is private to the gateway.
                if (state.peer) frame.set(state.peer, 1);
                NBNet.enqueue(state, frame);
            };
            return true;
        },

        directoryResponse(entries) {
            if (!Array.isArray(entries)) throw new Error('Invalid server list');
            const rows = [];
            let size = 0;
            const encoder = new TextEncoder();
            const clean = value => String(value ?? '').replace(/[\u0000-\u001f\u007f]/g, ' ').slice(0, 128);
            const count = value => Number.isInteger(value) && value >= 0 && value <= 255 ? value : 0;
            for (const entry of entries.slice(0, 1024)) {
                if (!NBNet.validIPv4Endpoint(entry)) continue;
                const endpoint = entry.address + ':' + entry.port;
                const joinURL = entry.transport === 'direct' ? 'direct' : NBNet.websocketURL(entry.joinURL);
                if (!joinURL || joinURL.length > 2048) continue;
                const row = [
                    endpoint, clean(entry.name) || endpoint, clean(entry.map), clean(entry.mode),
                    count(entry.players), count(entry.maxPlayers), entry.passworded === true ? 1 : 0, joinURL,
                ].join('\t');
                size += encoder.encode(row).length + 1;
                if (size >= 131072) break;
                rows.push(row);
            }
            return encoder.encode(rows.join('\n') + '\n\0');
        },
    },

    nb_web_is_single_player__deps: ['$NBNet'],
    nb_web_is_single_player__sig: 'i',
    nb_web_is_single_player__proxy: 'sync',
    nb_web_is_single_player() {
        return NBNet.config().singlePlayer === true ? 1 : 0;
    },

    nb_web_udp_socket__deps: ['$NBNet'],
    nb_web_udp_socket__sig: 'i',
    nb_web_udp_socket__proxy: 'sync',
    nb_web_udp_socket() {
        for (let id = 1; id < 64; ++id) {
            if (NBNet.sockets.has(id)) continue;
            NBNet.sockets.set(id, { incoming: [], pending: [], incomingBytes: 0, pendingBytes: 0 });
            return id;
        }
        return -1;
    },

    nb_web_udp_bind__deps: ['$NBNet'],
    nb_web_udp_bind__sig: 'iii',
    nb_web_udp_bind__proxy: 'sync',
    nb_web_udp_bind(id, port) {
        const state = NBNet.sockets.get(id);
        if (!state || state.failed || state.ws) return -1;
        if (NBNet.config().baseURL === null) return -1;
        const url = NBNet.apiURL('/net/udp');
        url.protocol = url.protocol === 'https:' ? 'wss:' : 'ws:';
        url.searchParams.set('mode', 'host');
        if (port) url.searchParams.set('port', port);
        state.host = true;
        return NBNet.openSocket(state, url.href) ? 0 : -1;
    },

    nb_web_udp_bound__deps: ['$NBNet'],
    nb_web_udp_bound__sig: 'iii',
    nb_web_udp_bound__proxy: 'sync',
    nb_web_udp_bound(id, address) {
        const state = NBNet.sockets.get(id);
        if (!state || state.failed) return -1;
        if (!state.bound) return 0;
        HEAPU8.set(state.bound, address);
        return 1;
    },

    nb_web_udp_host_addresses__deps: ['$NBNet'],
    nb_web_udp_host_addresses__sig: 'iii',
    nb_web_udp_host_addresses__proxy: 'sync',
    nb_web_udp_host_addresses(id, address) {
        const state = NBNet.sockets.get(id);
        if (!state?.host || state.failed || !state.bound || !state.room) return 0;
        if (state.room.localEndpoint) NBNet.writeIPv4Endpoint(state.room.localEndpoint, address);
        else HEAPU8.set(state.bound, address);

        const publicAddress = address + state.bound.length;
        if (state.room.publicEndpoint) NBNet.writeIPv4Endpoint(state.room.publicEndpoint, publicAddress);
        else HEAPU8.fill(0, publicAddress, publicAddress + state.bound.length);
        return 1;
    },

    nb_web_udp_host_gamespy__deps: ['$NBNet'],
    nb_web_udp_host_gamespy__sig: 'ii',
    nb_web_udp_host_gamespy__proxy: 'sync',
    nb_web_udp_host_gamespy(id) {
        const state = NBNet.sockets.get(id);
        return state?.host && !state.failed && state.bound && state.gameSpy ? 1 : 0;
    },

    nb_web_udp_host_status__deps: ['$NBNet', '$UTF8ToString'],
    nb_web_udp_host_status__sig: 'viiiiiii',
    nb_web_udp_host_status__proxy: 'sync',
    nb_web_udp_host_status(id, name, map, mode, players, maxPlayers, passworded) {
        const state = NBNet.sockets.get(id);
        if (!state?.host || state.failed || !state.bound || !state.gameSpy ||
            state.ws.readyState !== WebSocket.OPEN || state.ws.bufferedAmount >= NBNet.maxQueue) return;

        const status = {
            name: UTF8ToString(name, 20), map: UTF8ToString(map, 64), mode: UTF8ToString(mode, 32),
            players, maxPlayers, passworded: passworded !== 0,
        };
        const body = new TextEncoder().encode(JSON.stringify(status));
        const frame = new Uint8Array(body.length + 1);
        frame[0] = 3;
        frame.set(body, 1);
        state.ws.send(frame);
    },

    nb_web_udp_ready__deps: ['$NBNet'],
    nb_web_udp_ready__sig: 'iii',
    nb_web_udp_ready__proxy: 'sync',
    nb_web_udp_ready(id, conditions) {
        const state = NBNet.sockets.get(id);
        if (!state || state.failed) return -1;
        let ready = state.incoming.length ? 2 : 0;
        if (state.bound && (state.direct || state.ws.bufferedAmount < NBNet.maxQueue)) ready |= 1;
        return conditions & ready;
    },

    nb_web_udp_send__deps: ['$NBNet'],
    nb_web_udp_send__sig: 'iiii',
    nb_web_udp_send__proxy: 'sync',
    nb_web_udp_send(id, address, length) {
        const state = NBNet.sockets.get(id);
        if (!state || state.failed || length < NBNet.header || length > NBNet.maxFrame) return -1;
        const bytes = HEAPU8.subarray(address, address + length);
        const destination = NBNet.endpoint(bytes, 1);
        if (!state.host && !state.destination) {
            const selected = NBNet.selected;
            const options = selected?.endpoint === destination ? selected :
                destination === '192.0.2.1:23513' ? NBNet.config() : null;
            if (!options?.nativeTarget && !options?.joinURL) return 0;
            state.peer = bytes.slice(1, NBNet.header);
            state.destination = destination;
            const opened = options.nativeTarget
                ? NBNet.openDirect(state, options.nativeTarget, options.joinURL)
                : NBNet.openSocket(state, options.joinURL);
            if (!opened) {
                NBNet.close(state);
                return -1;
            }
        }
        // A joined socket cannot be used to send STUN, LAN or GameSpy traffic
        // to the connected player's game port.
        if (state.destination && state.destination !== destination) return 0;
        if (!state.bound) {
            if (state.pendingBytes + length > NBNet.maxQueue) return 0;
            state.pending.push(bytes.slice());
            state.pendingBytes += length;
        } else if (!NBNet.send(state, bytes)) return 0;
        return length - NBNet.header;
    },

    nb_web_udp_receive__deps: ['$NBNet'],
    nb_web_udp_receive__sig: 'iiii',
    nb_web_udp_receive__proxy: 'sync',
    nb_web_udp_receive(id, address, capacity) {
        const state = NBNet.sockets.get(id);
        if (!state || state.failed) return -1;
        while (state.incoming.length) {
            const frame = state.incoming.shift();
            state.incomingBytes -= frame.length;
            if (frame.length <= capacity) {
                HEAPU8.set(frame, address);
                return frame.length;
            }
        }
        return 0;
    },

    nb_web_udp_close__deps: ['$NBNet'],
    nb_web_udp_close__sig: 'vi',
    nb_web_udp_close__proxy: 'sync',
    nb_web_udp_close(id) {
        const state = NBNet.sockets.get(id);
        if (state) {
            NBNet.sockets.delete(id);
            NBNet.close(state);
        }
    },

    nb_web_set_join_target__deps: ['$NBNet'],
    nb_web_set_join_target__sig: 'iiii',
    nb_web_set_join_target__proxy: 'sync',
    nb_web_set_join_target(address, port, value) {
        const ip = Array.from(HEAPU8.subarray(address, address + 4)).join('.');
        const endpoint = ip + ':' + port;
        const target = UTF8ToString(value);
        if (target === 'direct') {
            NBNet.selected = { endpoint, nativeTarget: { address: ip, port } };
        } else {
            const joinURL = NBNet.websocketURL(target);
            if (!joinURL) return -1;
            NBNet.selected = { endpoint, joinURL };
        }
        return 0;
    },

    nb_web_request_directory__deps: ['$NBNet'],
    nb_web_request_directory__sig: 'i',
    nb_web_request_directory__proxy: 'sync',
    nb_web_request_directory() {
        const id = NBNet.nextRequest++;
        const request = { controller: new AbortController() };
        NBNet.requests.set(id, request);
        const timer = setTimeout(() => request.controller.abort(), 10000);
        const loadDirectory = NBNet.config().loadDirectory;
        Promise.resolve().then(() => typeof loadDirectory === 'function'
            ? loadDirectory(request.controller.signal) : {servers: []})
            .then(result => { request.bytes = NBNet.directoryResponse(result.servers); })
            .catch(() => { request.failed = true; })
            .finally(() => clearTimeout(timer));
        return id;
    },

    nb_web_poll_directory__deps: ['$NBNet'],
    nb_web_poll_directory__sig: 'iiii',
    nb_web_poll_directory__proxy: 'sync',
    nb_web_poll_directory(id, address, capacity) {
        const request = NBNet.requests.get(id);
        if (!request) return -1;
        if (!request.failed && !request.bytes) return 0;
        NBNet.requests.delete(id);
        if (request.failed) return -1;
        if (request.bytes.length > capacity) return -1;
        HEAPU8.set(request.bytes, address);
        return request.bytes.length;
    },

    nb_web_cancel_directory__deps: ['$NBNet'],
    nb_web_cancel_directory__sig: 'vi',
    nb_web_cancel_directory__proxy: 'sync',
    nb_web_cancel_directory(id) {
        const request = NBNet.requests.get(id);
        if (request) {
            NBNet.requests.delete(id);
            request.controller.abort();
        }
    },
});
