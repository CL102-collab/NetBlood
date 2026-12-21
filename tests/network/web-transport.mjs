import assert from "node:assert/strict";
import {readFile} from "node:fs/promises";
import {test} from "node:test";
import {setImmediate} from "node:timers/promises";
import {runInNewContext} from "node:vm";
import {rtcFingerprint, webTransportPins} from "../../website/browser/native-transport-certs.js";
import {connectNative} from "../../website/browser/native-transport.js";

const endpoint = {address: "192.0.2.10", port: 23513};

test("browser certificate pins match the native transport", async () => {
    const table = await readFile(new URL("../../source/build/src/webnet_certs_hashes.inc", import.meta.url), "utf8");
    const [rtc, wt] = table.split("static const unsigned char webnet_wt_cert_sha256");
    const decode = source => [...source.matchAll(/0x([\da-f]{2})/gi)].map(match => match[1]);
    assert.equal(rtcFingerprint, decode(rtc).join(":").toUpperCase());
    const hashes = decode(wt).join("");
    const start = Number(/WEBNET_WT_CERT_BASE\s+(\d+)/.exec(table)[1]);
    const period = Number(/WEBNET_WT_CERT_PERIOD\s+(\d+)/.exec(table)[1]);
    for (let i = 0; i < hashes.length / 64; ++i) {
        const pins = webTransportPins((start + i * period + 1) * 1000);
        const current = pins[i > 0 ? 1 : 0];
        assert.equal(current.algorithm, "sha-256");
        assert.equal(Buffer.from(current.value).toString("hex"), hashes.slice(i * 64, (i + 1) * 64));
    }
});

test("WebTransport carries whole and fragmented ENet datagrams", async t => {
    t.mock.method(Date, "now", () => Date.UTC(2026, 11, 18));
    const packets = [];
    let incoming;
    let finish;
    globalThis.WebTransport = class {
        constructor(url, options) {
            assert.equal(new URL(url).port, "23513");
            assert.equal(options.requireUnreliable, true);
            assert.ok(options.serverCertificateHashes.length);
            this.ready = Promise.resolve();
            this.closed = new Promise(resolve => { finish = resolve; });
            this.datagrams = {
                maxDatagramSize: 1024,
                readable: new ReadableStream({start(controller) { incoming = controller; }}),
                writable: new WritableStream({write(packet) { packets.push(packet); }}),
            };
        }
        close() {
            incoming.close();
            finish();
        }
    };
    const game = await connectNative(endpoint, new AbortController().signal);
    try {
        const small = Uint8Array.of(0x10, 0x20, 0x30);
        const large = Uint8Array.from({length: 1400}, (_, i) => i & 255);
        assert.equal(game.send(small), true);
        assert.equal(game.send(large), true);
        await setImmediate();
        assert.deepEqual(packets.map(packet => packet.length), [4, 1100, 310]);
        assert.deepEqual(packets[0], Uint8Array.of(0, ...small));
        assert.deepEqual(packets[1].slice(0, 5), Uint8Array.of(1, 0, 0, 0, 2));
        assert.deepEqual(packets[2].slice(0, 5), Uint8Array.of(1, 0, 0, 1, 2));
        const received = [];
        game.onmessage = packet => received.push(packet);
        incoming.enqueue(packets[2]);
        incoming.enqueue(packets[2]);
        incoming.enqueue(packets[1]);
        incoming.enqueue(packets[0]);
        await setImmediate();
        assert.deepEqual(received, [large, small]);
    } finally {
        game.close();
        delete globalThis.WebTransport;
    }
});

test("a failed WebTransport connection falls back to unordered WebRTC", async t => {
    t.mock.method(Date, "now", () => Date.UTC(2026, 11, 18));
    let channel, sent;
    globalThis.WebTransport = class {
        ready = Promise.reject(new Error("QUIC unavailable"));
        closed = Promise.resolve();
        close() {}
    };
    globalThis.RTCPeerConnection = class {
        createDataChannel(name, options) {
            assert.equal(options.negotiated, true);
            assert.equal(options.ordered, false);
            assert.equal(options.maxRetransmits, 0);
            channel = {readyState: "open", bufferedAmount: 0, send(packet) { sent = packet; }};
            return channel;
        }
        async createOffer() { return {type: "offer", sdp: "a=mid:0\r\n"}; }
        async setLocalDescription(offer) { this.localDescription = offer; }
        async setRemoteDescription(answer) {
            assert.match(answer.sdp, /a=candidate:.* 192\.0\.2\.10 23513 typ host/);
            channel.onopen();
        }
        close() {}
    };
    const game = await connectNative(endpoint, new AbortController().signal);
    try {
        assert.equal(game.send(Uint8Array.of(0x42)), true);
        assert.deepEqual(sent, Uint8Array.of(0, 0x42));
    } finally {
        game.close();
        delete globalThis.WebTransport;
        delete globalThis.RTCPeerConnection;
    }
});

test("the browser ENet adapter publishes the hosted room's public endpoint and status", async () => {
    const adapter = await readFile(new URL("../../source/build/src/browser_net.js", import.meta.url), "utf8");
    const memory = new Uint8Array(64);
    const encoder = new TextEncoder();
    const decoder = new TextDecoder();
    const hosted = [];
    const sent = [];
    let api, socket;
    class RoomSocket {
        static OPEN = 1;
        readyState = RoomSocket.OPEN;
        bufferedAmount = 0;
        constructor(url) {
            assert.equal(new URL(url).searchParams.get("mode"), "host");
            socket = this;
        }
        close() {}
        send(frame) { sent.push(frame); }
    }
    const environment = {
        addToLibrary(apiDefinition) { api = apiDefinition; },
        Module: {netbloodNetwork: {
            baseURL: "http://127.0.0.1:8765",
            game: "blood",
            onHosted: room => hosted.push(structuredClone(room)),
        }},
        location: {protocol: "http:"},
        WebSocket: RoomSocket, HEAPU8: memory, URL, Uint8Array, TextEncoder, setTimeout, clearTimeout,
        UTF8ToString(address, limit) {
            return decoder.decode(memory.subarray(address, Math.min(memory.indexOf(0, address), address + limit)));
        },
    };
    runInNewContext(adapter, environment);
    environment.NBNet = api.$NBNet;
    runInNewContext(api.$NBNet__postset, environment);
    const handle = api.nb_web_udp_socket();
    const room = {
        room: "hosted-room",
        joinURL: "ws://127.0.0.1:8765/net/udp?mode=join&game=blood&room=hosted-room",
        localEndpoint: {address: "192.168.0.55", port: 23513},
    };
    const local = {...room, address: "192.168.0.54", port: 23513, publicEndpoint: null};
    const publicEndpoint = {address: "192.0.2.10", port: 50000};
    const ready = Uint8Array.of(192, 168, 0, 54, 0x5b, 0xd9);
    const localAddress = Uint8Array.of(192, 168, 0, 55, 0x5b, 0xd9);
    const publicAddress = Uint8Array.of(192, 0, 2, 10, 0xc3, 0x50);
    const reportEndpoint = (endpoint, gameSpy) => {
        socket.onmessage({data: JSON.stringify({...room, publicEndpoint: endpoint, gameSpy})});
    };
    const publishStatus = socket => api.nb_web_udp_host_status(socket, 16, 32, 48, 2, 8, 1);
    try {
        assert.equal(api.nb_web_udp_bind(handle, 23513), 0);
        reportEndpoint(null, true);
        assert.deepEqual(hosted, []);
        assert.equal(api.nb_web_udp_host_gamespy(handle), 0);
        socket.onmessage({data: Uint8Array.of(2, ...ready).buffer});
        assert.equal(api.nb_web_udp_host_gamespy(handle), 1);
        assert.deepEqual(hosted, [local]);
        assert.equal(api.nb_web_udp_host_addresses(handle, 0), 1);
        assert.deepEqual(memory.slice(0, 12), Uint8Array.of(...localAddress, 0, 0, 0, 0, 0, 0));

        reportEndpoint(publicEndpoint);
        reportEndpoint(publicEndpoint);
        reportEndpoint({...publicEndpoint, port: 65536});
        assert.deepEqual(hosted, [local, {...local, publicEndpoint}]);
        assert.equal(api.nb_web_udp_host_addresses(handle, 0), 1);
        assert.deepEqual(memory.slice(0, 12), Uint8Array.of(...localAddress, ...publicAddress));
        assert.equal(api.nb_web_udp_bound(handle, 0), 1);
        assert.deepEqual(memory.slice(0, ready.length), ready);

        const packet = Uint8Array.of(1, 192, 0, 2, 10, 0x5b, 0xd9, 0x42);
        memory.set(packet);
        assert.equal(api.nb_web_udp_send(handle, 0, packet.length), 1);
        assert.deepEqual(sent, [packet]);

        memory.set(encoder.encode("Blood co-op"), 16);
        memory.set(encoder.encode("E1M1.MAP"), 32);
        memory.set(encoder.encode("Co-op"), 48);
        publishStatus(handle);
        assert.equal(sent.length, 2);
        assert.equal(sent[1][0], 3);
        assert.deepEqual(JSON.parse(decoder.decode(sent[1].subarray(1))), {
            name: "Blood co-op", map: "E1M1.MAP", mode: "Co-op", players: 2, maxPlayers: 8, passworded: true,
        });

        reportEndpoint(null);
        assert.deepEqual(hosted, [local, {...local, publicEndpoint}, local]);
        assert.equal(api.nb_web_udp_host_addresses(handle, 0), 1);
        assert.deepEqual(memory.slice(0, 12), Uint8Array.of(...localAddress, 0, 0, 0, 0, 0, 0));
    } finally {
        api.nb_web_udp_close(handle);
    }
    assert.equal(hosted.at(-1), null);

    for (const gameSpy of [undefined, false]) {
        const legacyHandle = api.nb_web_udp_socket();
        try {
            assert.equal(api.nb_web_udp_bind(legacyHandle, 23513), 0);
            reportEndpoint(null, gameSpy);
            socket.onmessage({data: Uint8Array.of(2, ...ready).buffer});
            assert.equal(api.nb_web_udp_host_gamespy(legacyHandle), 0);
            publishStatus(legacyHandle);
            assert.equal(sent.length, 2);
        } finally {
            api.nb_web_udp_close(legacyHandle);
        }
    }
});
