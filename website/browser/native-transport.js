// Adapted from the NNBuild web transport client by aabluedragon.
// SPDX-License-Identifier: GPL-2.0-only
import {rtcFingerprint, webTransportPins} from "./native-transport-certs.js";

const datagramSize = 1100;
const fragmentHeader = 5;
const fragmentSize = datagramSize - fragmentHeader;
const maxFragments = 16;
const connectTimeout = 5000;

async function waitForConnection(ready, signal) {
  let abort;
  try {
    await Promise.race([ready, new Promise((resolve, reject) => {
      abort = () => reject(signal.reason);
      if (signal.aborted) abort();
      else signal.addEventListener("abort", abort, {once: true});
    })]);
  } finally {
    signal.removeEventListener("abort", abort);
  }
}

async function openWebTransport(url, pins, signal) {
  const transport = new WebTransport(url, {
    serverCertificateHashes: pins,
    requireUnreliable: true,
    congestionControl: "low-latency",
  });
  const close = () => transport.close();
  transport.closed.catch(() => {});
  try {
    await waitForConnection(transport.ready, signal);
  } catch (error) {
    close();
    throw error;
  }

  const datagrams = transport.datagrams;
  // These setters vary between Chromium versions.
  try {
    datagrams.incomingHighWaterMark = 256;
    datagrams.outgoingHighWaterMark = 256;
    datagrams.outgoingMaxAge = 1000;
  } catch {}

  const writer = (datagrams.writable || datagrams.createWritable()).getWriter();
  const reader = datagrams.readable.getReader();
  let pendingWrites = 0;
  let closed = false;
  const connection = {
    onmessage: null,
    onclose: null,
    close,
    send(packet) {
      if (closed || pendingWrites >= 256) return false;
      ++pendingWrites;
      void writer.write(packet).catch(close).finally(() => --pendingWrites);
      return true;
    },
  };
  const finish = () => {
    if (closed) return;
    closed = true;
    connection.onclose?.();
  };
  void transport.closed.then(finish, finish);
  void (async () => {
    try {
      while (!closed) {
        const {value, done} = await reader.read();
        if (done) break;
        connection.onmessage?.(value);
      }
    } catch {
      close();
    } finally {
      reader.releaseLock();
    }
  })();
  return connection;
}

async function openWebRTC(address, port, signal) {
  const peer = new RTCPeerConnection({iceServers: []});
  const close = () => peer.close();
  let channel;
  try {
    channel = peer.createDataChannel("netblood", {
      negotiated: true, id: 0, ordered: false, maxRetransmits: 0,
    });
    channel.binaryType = "arraybuffer";
    const ready = new Promise((resolve, reject) => {
      channel.onopen = resolve;
      channel.onerror = () => reject(new Error("WebRTC channel failed."));
      channel.onclose = () => reject(new Error("WebRTC channel closed."));
    });
    const describeHost = async () => {
      await peer.setLocalDescription(await peer.createOffer());
      const mediaID = /^a=mid:(\S+)\s*$/m.exec(peer.localDescription.sdp)?.[1] || "0";
      const family = address.includes(":") ? "IP6" : "IP4";
      // Match the native ICE-lite endpoint's fixed credentials and channel.
      const sdp = [
        "v=0",
        "o=- 1 1 IN IP4 0.0.0.0",
        "s=-",
        "t=0 0",
        "a=ice-lite",
        "a=group:BUNDLE " + mediaID,
        "m=application " + port + " UDP/DTLS/SCTP webrtc-datachannel",
        "c=IN " + family + " " + address,
        "a=mid:" + mediaID,
        "a=ice-ufrag:nnbuild",
        "a=ice-pwd:nnbuildnnbuildnnbuildnnbuild",
        "a=fingerprint:sha-256 " + rtcFingerprint,
        "a=setup:passive",
        "a=sctp-port:5000",
        "a=max-message-size:1200",
        "a=candidate:1 1 udp 2130706431 " + address + " " + port + " typ host",
        "a=end-of-candidates",
        "",
      ].join("\r\n");
      await peer.setRemoteDescription({type: "answer", sdp});
    };
    await waitForConnection(Promise.all([describeHost(), ready]), signal);
  } catch (error) {
    close();
    throw error;
  }

  const connection = {
    onmessage: null,
    onclose: null,
    close,
    send(packet) {
      if (channel.readyState !== "open" || channel.bufferedAmount > 256 * 1024) return false;
      try {
        channel.send(packet);
        return true;
      } catch {
        return false;
      }
    },
  };
  channel.onmessage = event => {
    if (event.data instanceof ArrayBuffer) connection.onmessage?.(new Uint8Array(event.data));
  };
  channel.onerror = channel.onclose = () => connection.onclose?.();
  peer.onconnectionstatechange = () => {
    if (peer.connectionState === "failed" || peer.connectionState === "closed") connection.onclose?.();
  };
  return connection;
}

function gameDatagrams(transport) {
  const incoming = new Map();
  let nextNumber = 0;
  const connection = {
    onmessage: null,
    onclose: null,
    close: () => transport.close(),
    send(bytes) {
      if (bytes.length < datagramSize) {
        const packet = new Uint8Array(bytes.length + 1);
        packet.set(bytes, 1);
        return transport.send(packet);
      }
      const pieces = Math.ceil(bytes.length / fragmentSize);
      if (pieces > maxFragments) return false;
      const number = nextNumber++ & 0xffff;
      for (let i = 0; i < pieces; ++i) {
        const fragment = bytes.subarray(i * fragmentSize, (i + 1) * fragmentSize);
        const packet = new Uint8Array(fragmentHeader + fragment.length);
        packet.set([1, number & 255, number >> 8, i, pieces]);
        packet.set(fragment, fragmentHeader);
        if (!transport.send(packet)) return false;
      }
      return true;
    },
  };

  transport.onclose = () => connection.onclose?.();
  transport.onmessage = packet => {
    if (packet.length < 2 || packet.length > datagramSize) return;
    if (packet[0] === 0) {
      connection.onmessage?.(packet.subarray(1));
      return;
    }
    if (packet[0] !== 1 || packet.length <= fragmentHeader) return;
    const number = packet[1] | (packet[2] << 8);
    const index = packet[3], pieces = packet[4];
    const payload = packet.subarray(fragmentHeader);
    if (pieces < 2 || pieces > maxFragments || index >= pieces ||
        (index + 1 < pieces && payload.length !== fragmentSize)) return;
    let entry = incoming.get(number);
    if (entry && entry.fragments.length !== pieces) return;
    if (!entry) {
      if (incoming.size >= 4) incoming.delete(incoming.keys().next().value);
      entry = {fragments: new Array(pieces), count: 0};
      incoming.set(number, entry);
    }
    if (entry.fragments[index]) return;
    entry.fragments[index] = payload;
    if (++entry.count !== pieces) return;
    incoming.delete(number);
    const bytes = new Uint8Array((pieces - 1) * fragmentSize + entry.fragments[pieces - 1].length);
    entry.fragments.forEach((fragment, i) => bytes.set(fragment, i * fragmentSize));
    connection.onmessage?.(bytes);
  };
  return connection;
}

export async function connectNative({address, port}, signal) {
  if (!Number.isInteger(port) || port < 1 || port > 65535 ||
      typeof address !== "string" || !/^[-.:[\]a-z\d]+$/i.test(address)) {
    throw new Error("Invalid native server address.");
  }
  const host = address.includes(":") && !address.startsWith("[") ? "[" + address + "]" : address;
  const target = new URL("https://" + host + ":" + port + "/nnbuild");
  const pins = webTransportPins();
  let webTransportError;

  if (typeof WebTransport === "function" && pins.length) {
    try {
      const connection = await openWebTransport(
        target.href, pins, AbortSignal.any([signal, AbortSignal.timeout(connectTimeout)]));
      console.info("NetBlood connected to " + target.host + " over WebTransport.");
      return gameDatagrams(connection);
    } catch (error) {
      signal.throwIfAborted();
      webTransportError = error;
    }
  }

  const numeric = target.hostname.replace(/^\[|\]$/g, "");
  if (typeof RTCPeerConnection === "function" && (numeric.includes(":") || /^\d+(\.\d+){3}$/.test(numeric))) {
    const connection = await openWebRTC(
      numeric, port, AbortSignal.any([signal, AbortSignal.timeout(connectTimeout)]));
    console.info("NetBlood connected to " + target.host + " over WebRTC.");
    return gameDatagrams(connection);
  }

  throw webTransportError || new Error("Use a numeric server address for WebRTC.");
}
