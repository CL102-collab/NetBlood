import {createBrowserAudio} from "./audio.js";
import {loadGameFiles, MissingGameFilesError, remember, remembered} from "./game-files.js?v=3";
import {connectNative} from "./native-transport.js";

const launcherURL = new URL(import.meta.url);
const configURL = new URL("./site-config.js", launcherURL);
configURL.search = launcherURL.search;
const {siteConfig} = await import(configURL.href);

const byId = id => document.getElementById(id);
const launcher = byId("launcher");
const controls = byId("launch-controls");
const game = byId("game");
const renderer = byId("renderer");
const resolution = byId("resolution");
const mode = byId("mode");
const folderName = byId("folder-name");
const pickMissingFiles = byId("pick-missing-files");
const missingFilesInput = byId("missing-files");
const joinControls = byId("join-controls");
const joinURL = byId("join-url");
const servers = byId("servers");
const serverStatus = byId("server-status");
const startStatus = byId("start-status");
const stage = byId("game-stage");
const gameStatus = byId("game-status");
const gameScreen = byId("game-screen");
const canvas = byId("canvas");
const fullscreenButton = byId("game-fullscreen");
const returnButton = byId("return-to-launcher");

const gameModules = {
  blood: "nblood.mjs",
  duke: "rednukem.mjs",
};
const folders = new Map();
const defaultGamePort = 23513;
const loopback = isLoopbackHost(location.hostname);
const bridgeURL = configuredHTTPS(siteConfig.bridgeURL)?.origin ?? (loopback ? location.origin : null);
const serverListURL = configuredHTTPS(siteConfig.serverListURL)?.href;
const listedEndpoints = new Map();
let directoryRequest;
let directNative = false;
let bridgeInvite = false;
let missingFilesSelection;

function isLoopbackHost(hostname) {
  return hostname === "127.0.0.1" || hostname === "localhost";
}

function isLocalNativeAddress(address) {
  const [first, second] = address.split(".").map(Number);
  return first === 10 || first === 127 || (first === 169 && second === 254) ||
    (first === 172 && second >= 16 && second <= 31) || (first === 192 && second === 168) ||
    (first === 100 && second >= 64 && second <= 127);
}

function configuredHTTPS(value) {
  if (typeof value !== "string" || !value) {
    return null;
  }
  try {
    const url = new URL(value);
    if (url.protocol === "https:" && !url.username && !url.password && !url.hash) {
      return url;
    }
  } catch {
    // Ignore invalid deployment endpoints and use the local defaults.
  }
  return null;
}

function showStatus(element, message, error = false) {
  element.textContent = message;
  element.dataset.error = String(error);
}

function showFolder() {
  folderName.textContent = folders.get(game.value)?.directory.name ?? "No folder selected";
}

function clearMissingFilesSelection() {
  missingFilesSelection = undefined;
  pickMissingFiles.hidden = true;
  missingFilesInput.value = "";
}

function showMissingFiles(error, selectedGame, folder) {
  missingFilesSelection = {game: selectedGame, folder, missing: error.files};
  missingFilesInput.accept = [...new Set(error.files.map(name => name.slice(name.lastIndexOf("."))))].join(",");
  pickMissingFiles.hidden = false;
  showStatus(startStatus, error.message + " If the files are in the folder, choose them directly.", true);
}

function importMissingFiles() {
  const selection = missingFilesSelection;
  if (!selection || selection.game !== game.value || folders.get(selection.game) !== selection.folder) {
    return;
  }
  const files = Array.from(missingFilesInput.files).filter(file => selection.missing.includes(file.name.toLowerCase()));
  missingFilesInput.value = "";
  const missing = selection.missing.filter(name => !files.some(file => file.name.toLowerCase() === name));
  if (files.length) {
    selection.folder.files.push(...files);
    void remember("folder-" + selection.game, selection.folder)
      .catch(error => console.warn("Could not remember the selected game files.", error));
  }
  if (missing.length) {
    selection.missing = missing;
    showStatus(startStatus, "Choose " + missing.join(", ") + " from the selected game folder.", true);
  } else {
    clearMissingFilesSelection();
    showStatus(startStatus, "Required game files selected. Press Play to start.");
    byId("play").focus();
  }
}

function supportsWebGL2() {
  try {
    const context = new OffscreenCanvas(1, 1).getContext("webgl2", {
      alpha: false, depth: false, stencil: false, antialias: false,
      preserveDrawingBuffer: true, powerPreference: "high-performance",
    });
    if (!context || context.isContextLost()) {
      return false;
    }
    context.getExtension("WEBGL_lose_context")?.loseContext();
    return true;
  } catch {
    return false;
  }
}

async function supportsWebGPU() {
  let timeout;
  try {
    const gpu = navigator.gpu;
    if (!gpu || !new OffscreenCanvas(1, 1).getContext("webgpu")) {
      return false;
    }
    // Let the launcher start even if the browser's GPU process stalls.
    const adapter = await Promise.race([
      gpu.requestAdapter({powerPreference: "high-performance"}),
      new Promise(resolve => { timeout = setTimeout(resolve, 5000, null); }),
    ]);
    return Boolean(adapter);
  } catch {
    return false;
  } finally {
    clearTimeout(timeout);
  }
}

function parseJoinURL(value) {
  let endpoint;
  try {
    endpoint = new URL(value);
  } catch {
    throw new Error("Enter a server WebSocket URL.");
  }
  if (!["ws:", "wss:"].includes(endpoint.protocol) || endpoint.username || endpoint.password || endpoint.hash) {
    throw new Error("Use a ws:// or wss:// server URL without credentials or a fragment.");
  }
  if (location.protocol === "https:" && endpoint.protocol !== "wss:") {
    throw new Error("Use the server’s secure wss:// URL.");
  }
  return endpoint.href;
}

function parseNativeAddress(input) {
  const match = /^([a-z0-9.-]+)(?::([0-9]+))?$/i.exec(input);
  if (!match) {
    throw new Error("Enter a hostname or IPv4 address with an optional port, or a WebSocket URL.");
  }

  const address = match[1].toLowerCase();
  const hostname = address.endsWith(".") ? address.slice(0, -1) : address;
  const labels = hostname.split(".");
  if (labels.every(label => /^[0-9]+$/.test(label))) {
    if (address !== hostname || labels.length !== 4 ||
        labels.some(label => !/^(?:0|[1-9][0-9]{0,2})$/.test(label) || Number(label) > 255)) {
      throw new Error("Enter a valid IPv4 address, such as 192.168.1.20.");
    }
  } else if (hostname.length > 253 ||
      labels.some(label => !/^[a-z0-9](?:[a-z0-9-]{0,61}[a-z0-9])?$/.test(label))) {
    throw new Error("Enter a valid hostname, such as netblood.example.");
  }

  const port = match[2] === undefined ? defaultGamePort : Number(match[2]);
  if (!Number.isInteger(port) || port < 1 || port > 65535) {
    throw new Error("Choose a UDP port from 1 through 65535.");
  }
  return {address, port};
}

function joinEndpoint(value, selectedGame) {
  const input = value.trim();
  if (input.includes("://")) {
    return {joinURL: parseJoinURL(input)};
  }
  const target = parseNativeAddress(input);
  const localRelay = directNative ? nativeBridgeEndpoint(target, selectedGame) : undefined;
  if (bridgeInvite) {
    if (!localRelay) {
      throw new Error(directoryRequest
        ? "Wait for the local server list to load, then try this invite again."
        : "Open this invite in the local NetBlood browser launcher.");
    }
    return {joinURL: localRelay};
  }
  const relayURL = listedEndpoints.get(target.address + ":" + target.port) ?? localRelay;
  return {nativeTarget: target, joinURL: relayURL};
}

function nativeBridgeEndpoint(target, selectedGame) {
  const endpoint = new URL("/net/udp", bridgeURL);
  endpoint.protocol = endpoint.protocol === "https:" ? "wss:" : "ws:";
  endpoint.search = new URLSearchParams({
    mode: "join", game: selectedGame, address: target.address, port: target.port,
  });
  return endpoint.href;
}

function selectEndpoint(endpoint) {
  bridgeInvite = false;
  joinURL.value = endpoint;
  for (const button of servers.querySelectorAll("button")) {
    button.setAttribute("aria-pressed", String(button.dataset.endpoint === endpoint));
  }
}

async function fetchDirectory(url, selectedGame, signal) {
  const response = await fetch(url, {signal, cache: "no-store"});
  if (!response.ok) {
    throw new Error("Server list request failed.");
  }

  const listing = await response.json();
  if (!Array.isArray(listing.servers)) {
    throw new Error("Invalid server list.");
  }
  return {
    servers: listing.servers.filter(server => server && (!server.game || server.game === selectedGame)),
    directNative: listing.directNative === true,
  };
}

async function loadDirectory(selectedGame, signal) {
  const bridgeDirectory = bridgeURL ? new URL("/net/servers", bridgeURL) : null;
  bridgeDirectory?.searchParams.set("game", selectedGame);
  // Return any available results before the in-game request times out.
  const requestSignal = serverListURL ? AbortSignal.any([signal, AbortSignal.timeout(8000)]) : signal;
  const [bridge, remote] = await Promise.allSettled([
    bridgeDirectory && fetchDirectory(bridgeDirectory, selectedGame, requestSignal),
    serverListURL && fetchDirectory(serverListURL, selectedGame, requestSignal),
  ]);
  signal.throwIfAborted();
  if (!bridge.value && remote.status === "rejected") {
    throw remote.reason;
  }
  if (!remote.value && bridge.status === "rejected") {
    throw bridge.reason;
  }
  return {
    servers: [...(bridge.value?.servers ?? []), ...(remote.value?.servers ?? [])],
    directNative: bridge.value?.directNative === true,
  };
}

function listedEndpoint(server) {
  let relayURL;
  if (typeof server.joinURL === "string" && server.joinURL) {
    try {
      relayURL = parseJoinURL(server.joinURL);
    } catch {
      // A server can advertise a usable direct address without a valid relay URL.
    }
  }

  if ((server.transport === "direct" || (!relayURL && directNative && server.hosting === "native")) &&
      typeof server.address === "string") {
    const target = parseNativeAddress(server.address + (server.port ? ":" + server.port : ""));
    return {endpoint: target.address + ":" + target.port, relayURL};
  }
  return relayURL ? {endpoint: relayURL} : null;
}

async function refreshServers() {
  directoryRequest?.abort();
  const request = new AbortController();
  directoryRequest = request;
  const selectedGame = game.value;
  servers.replaceChildren();
  listedEndpoints.clear();
  showStatus(serverStatus, "Loading servers…");

  try {
    const listing = await loadDirectory(selectedGame, request.signal);
    if (request.signal.aborted) {
      return;
    }
    directNative = listing.directNative === true;

    for (const server of listing.servers) {
      let route;
      try {
        route = listedEndpoint(server);
      } catch {
        continue;
      }
      if (!route || listedEndpoints.has(route.endpoint)) {
        continue;
      }
      const {endpoint, relayURL} = route;
      listedEndpoints.set(endpoint, relayURL);

      const row = document.createElement("li");
      const button = document.createElement("button");
      const label = document.createElement("span");
      const hosting = document.createElement("span");
      button.type = "button";
      button.dataset.endpoint = endpoint;
      button.setAttribute("aria-pressed", String(joinURL.value === endpoint));
      label.textContent = server.name || endpoint;
      hosting.textContent = server.hosting === "browser" ? "Browser host" : "Native host";
      hosting.className = "hint";
      button.append(label, hosting);
      button.addEventListener("click", () => selectEndpoint(endpoint));
      row.append(button);
      servers.append(row);
    }

    showStatus(serverStatus, servers.childElementCount ? "" : "No joinable servers are listed. You can enter a server address.");
  } catch (error) {
    if (!request.signal.aborted) {
      showStatus(serverStatus, "The server list is unavailable. You can enter a server address.", true);
    }
  } finally {
    if (directoryRequest === request) {
      directoryRequest = null;
    }
  }
}

function updateMode() {
  const joining = mode.value === "join";
  joinControls.hidden = !joining;
  joinURL.disabled = !joining;
  joinURL.required = joining;
  byId("play").textContent = {solo: "Play", join: "Join game", host: "Host game"}[mode.value];
}

function showInvite(selectedGame, room) {
  const url = new URL(location.href);
  const relayURL = new URL(parseJoinURL(room.joinURL));
  const advertised = room.address && room.port ? room : null;
  const advertisedIsLocal = advertised && isLocalNativeAddress(advertised.address);
  const publicEndpoint = room.publicEndpoint === undefined && !advertisedIsLocal ? advertised : room.publicEndpoint;
  const localEndpoint = room.localEndpoint ?? (advertisedIsLocal ? advertised : null);
  const publicTarget = publicEndpoint ? publicEndpoint.address + ":" + publicEndpoint.port : "";
  const localTarget = localEndpoint ? localEndpoint.address + ":" + localEndpoint.port : "";
  const inviteTarget = publicTarget || localTarget;
  const inviteThroughLocalBridge = inviteTarget && isLoopbackHost(relayURL.hostname);
  url.search = "";
  url.hash = "";
  url.searchParams.set("game", selectedGame);
  url.searchParams.set("join", inviteThroughLocalBridge ? inviteTarget : relayURL.href);
  if (inviteThroughLocalBridge) {
    url.searchParams.set("via", "udp-bridge");
  }
  let inviteURL = url.href;
  if (!inviteThroughLocalBridge && typeof room.inviteURL === "string") {
    try {
      const provided = new URL(room.inviteURL);
      if (["https:", "http:"].includes(provided.protocol) && !provided.username && !provided.password) {
        inviteURL = provided.href;
      }
    } catch {
      // Use the launcher URL when the service has no usable invite.
    }
  }
  byId("invite-url").value = inviteURL;
  byId("public-address").textContent = publicTarget;
  byId("public-address-field").hidden = !publicTarget;
  byId("local-address").textContent = localTarget;
  byId("local-address-field").hidden = !localTarget || localTarget === publicTarget;
  byId("invite").hidden = false;
}

async function pickFolder() {
  const selectedGame = game.value;
  try {
    const directory = await window.showDirectoryPicker({id: "netblood-" + selectedGame, mode: "readwrite"});
    const folder = {directory, files: []};
    folders.set(selectedGame, folder);
    clearMissingFilesSelection();
    showStatus(startStatus, "");
    try {
      await remember("folder-" + selectedGame, folder);
    } finally {
      showFolder();
    }
  } catch (error) {
    if (error.name !== "AbortError") {
      showStatus(startStatus, error.message, true);
    }
  }
}

async function launch(event) {
  event.preventDefault();
  const selectedGame = game.value;
  const selectedMode = mode.value;
  const folder = folders.get(selectedGame);
  if (!folder) {
    showStatus(startStatus, "Choose the game data folder first.", true);
    byId("pick-folder").focus();
    return;
  }
  const {directory, files: selectedFiles} = folder;

  const [width, height] = resolution.value.split("x").map(Number);
  const selectedRenderer = renderer.value;
  const software = selectedRenderer === "software";
  const bpp = software ? 8 : 32;
  const args = ["-usecwd", "-web-video", [width, height, bpp].join("x")];
  if (selectedRenderer === "webgpu") {
    args.push("-webgpu");
  }
  const profile = new URLSearchParams(location.search).get("webgl-profile");
  if (selectedRenderer === "webgl" && profile !== null) {
    args.push(profile ? "-webgl-profile=" + profile : "-webgl-profile");
  }
  let connection;
  let browserAudio;
  let saves;
  let saveTimer;
  let ended = false;
  let saveFailed = false;
  let webgpuError;
  let engineError;
  const keyboard = navigator.keyboard;
  const canLockKeys = document.fullscreenEnabled && typeof keyboard?.lock === "function";
  const windowedHint = "Rebind Crouch in the game’s controls to avoid Ctrl+W in windowed play.";
  const gameHint = "Click the game to capture keyboard and mouse. " +
    (canLockKeys ? "Use Fullscreen or Alt+Enter to keep Ctrl+W in the game." : windowedHint);

  function releaseKeyboardOnExit() {
    if (document.fullscreenElement !== gameScreen) {
      keyboard.unlock();
      canvas.focus();
    }
  }

  async function leaveFullscreen() {
    if (canLockKeys) {
      keyboard.unlock();
    }
    if (document.fullscreenElement === gameScreen) {
      await document.exitFullscreen().catch(() => {});
    }
  }

  async function toggleFullscreen() {
    if (fullscreenButton.disabled) {
      return;
    }
    fullscreenButton.disabled = true;
    try {
      if (document.fullscreenElement === gameScreen) {
        await leaveFullscreen();
        return;
      }
      await gameScreen.requestFullscreen();
      if (!ended && document.fullscreenElement === gameScreen) {
        // Keep Esc available to the game menu. Holding Esc still exits fullscreen.
        await keyboard.lock(["KeyA", "KeyD", "KeyS", "KeyW", "Escape"]);
      }
      if (ended || document.fullscreenElement !== gameScreen) {
        await leaveFullscreen();
        return;
      }
      canvas.focus();
      if (!saveFailed) {
        showStatus(gameStatus, gameHint);
      }
    } catch {
      await leaveFullscreen();
      if (!ended && !saveFailed) {
        showStatus(gameStatus, "Fullscreen keyboard capture failed. " + windowedHint, true);
      }
    } finally {
      fullscreenButton.disabled = false;
    }
  }

  function handleFullscreenShortcut(event) {
    if (event.key !== "Enter" || !event.altKey || event.ctrlKey || event.metaKey || event.shiftKey) {
      return;
    }
    event.preventDefault();
    // Keep the game from also handling the fullscreen shortcut as an Enter press.
    event.stopPropagation();
    if (!event.repeat) {
      void toggleFullscreen();
    }
  }

  async function saveWhilePlaying() {
    if (!saves || saves.syncing || ended) {
      return;
    }
    try {
      await saves.flush();
      if (saveFailed && !ended) {
        showStatus(gameStatus, gameHint);
      }
      saveFailed = false;
    } catch (error) {
      if (!ended) {
        showStatus(gameStatus, "Could not write to .config. " + error.message, true);
      }
      saveFailed = true;
    }
  }

  async function finish(message, failed = false) {
    if (ended) {
      return;
    }
    ended = true;
    clearInterval(saveTimer);
    document.removeEventListener("visibilitychange", saveWhilePlaying);
    gameScreen.removeEventListener("fullscreenchange", releaseKeyboardOnExit);
    fullscreenButton.removeEventListener("click", toggleFullscreen);
    canvas.removeEventListener("keydown", handleFullscreenShortcut);
    fullscreenButton.hidden = true;
    void leaveFullscreen();
    browserAudio?.close();
    byId("invite").hidden = true;
    if (failed && selectedRenderer === "webgpu") {
      message = (webgpuError || message) + " Choose Software in the launcher to try again.";
    }
    showStatus(gameStatus, message, failed);
    try {
      await saves?.flush();
    } catch (error) {
      showStatus(gameStatus, message + " Could not write to .config. " + error.message, true);
    }
    returnButton.hidden = false;
  }

  try {
    if (selectedMode === "join") {
      connection = joinEndpoint(joinURL.value, selectedGame);
      if (selectedGame === "blood") {
        args.push("-client", "192.0.2.1", "-port", "23513");
      } else {
        args.push("-connect", "192.0.2.1:23513");
      }
    } else if (selectedMode === "host") {
      args.push("-server", "8");
    }

    controls.disabled = true;
    browserAudio = createBrowserAudio({onError: message => console.warn(message)});
    if (await directory.requestPermission({mode: "readwrite"}) !== "granted") {
      throw new Error("Allow read and write access to the selected game folder.");
    }
    void remember("settings", settings => ({...settings, game: selectedGame, width, height}))
      .catch(error => console.warn("Could not remember browser settings.", error));
    showStatus(startStatus, "Reading game data…");
    const buildPath = software ? "./build/software/" : "./build/";
    const moduleURL = new URL(buildPath + gameModules[selectedGame], import.meta.url);
    // Bypass engine files cached by bundles that predate no-store.
    moduleURL.searchParams.set("v", siteConfig.buildRevision || "5");
    const [files, module] = await Promise.all([loadGameFiles(selectedGame, directory, selectedFiles), import(moduleURL.href)]);

    clearMissingFilesSelection();
    showStatus(startStatus, "Starting the game…");
    canvas.width = width;
    canvas.height = height;
    gameScreen.style.setProperty("--game-aspect-ratio", width / height);
    stage.hidden = false;

    await module.default({
      canvas,
      arguments: args,
      locateFile: name => new URL(name + moduleURL.search, moduleURL).href,
      mainScriptUrlOrBlob: moduleURL.href,
      browserAudio,
      netbloodNetwork: {
        game: selectedGame,
        singlePlayer: selectedMode === "solo",
        baseURL: bridgeURL,
        loadDirectory: signal => loadDirectory(selectedGame, signal),
        connectNative,
        ...connection,
        onHosted: room => {
          if (ended || !room) {
            byId("invite").hidden = true;
          } else {
            showInvite(selectedGame, room);
          }
        },
      },
      preRun: [runtime => {
        saves = files.mount(runtime.FS);
        saveTimer = setInterval(saveWhilePlaying, 1000);
        document.addEventListener("visibilitychange", saveWhilePlaying);
      }],
      printErr: message => {
        console.error(message);
        const detail = /\b(?:ERROR|FATAL)\s*\|\s*(.+)/.exec(message)?.[1];
        if (detail) {
          engineError = detail;
        }
      },
      onWebGPUError: message => { webgpuError = message; },
      onExit: code => void finish(code === 0 ? "Game ended." : "Game exited with code " + code + "." +
        (engineError ? " " + engineError : ""),
        code !== 0 || Boolean(webgpuError)),
      onAbort: error => void finish("The game stopped. " + error, true),
    });

    launcher.hidden = true;
    if (!ended) {
      if (canLockKeys) {
        fullscreenButton.addEventListener("click", toggleFullscreen);
        canvas.addEventListener("keydown", handleFullscreenShortcut);
        gameScreen.addEventListener("fullscreenchange", releaseKeyboardOnExit);
        fullscreenButton.hidden = false;
      }
      if (!saveFailed) {
        showStatus(gameStatus, gameHint);
      }
      canvas.focus();
    }
  } catch (error) {
    if (!stage.hidden) {
      launcher.hidden = true;
      await finish("The game could not start. " + error.message, true);
    } else {
      browserAudio?.close();
      controls.disabled = false;
      if (error instanceof MissingGameFilesError) {
        showMissingFiles(error, selectedGame, folder);
      } else {
        showStatus(startStatus, error.message, true);
      }
    }
  }
}

async function ensureIsolation() {
  const workerURL = new URL("./isolation-worker.js", import.meta.url);
  const reloadKey = "netblood-isolation-reload:" + workerURL.pathname;
  if (crossOriginIsolated) {
    try {
      sessionStorage.removeItem(reloadKey);
    } catch {
      // The server already provided isolation, so no reload is needed.
    }
    return true;
  }
  if (!isSecureContext || !("serviceWorker" in navigator)) {
    showStatus(startStatus, "Open the game over HTTPS or use the local launcher.", true);
    return false;
  }

  const workers = navigator.serviceWorker;
  let timeout;
  function stopWaiting() {
    clearTimeout(timeout);
    workers.removeEventListener("controllerchange", reloadWhenControlled);
  }
  function failed() {
    stopWaiting();
    showStatus(startStatus, "The browser worker could not enable isolation. Reload this page or use the local launcher.", true);
  }
  function reloadWhenControlled() {
    if (workers.controller?.scriptURL !== workerURL.href) {
      return;
    }
    try {
      if (sessionStorage.getItem(reloadKey)) {
        failed();
        return;
      }
      sessionStorage.setItem(reloadKey, "1");
    } catch {
      failed();
      return;
    }
    stopWaiting();
    location.reload();
  }

  showStatus(startStatus, "Starting the browser worker…");
  workers.addEventListener("controllerchange", reloadWhenControlled);
  timeout = setTimeout(failed, 10000);
  try {
    await workers.register(workerURL);
    reloadWhenControlled();
  } catch {
    failed();
  }
  return false;
}

async function initialize() {
  if (!window.showDirectoryPicker) {
    showStatus(startStatus, "Open in desktop Chrome or Edge to select a writable game folder.", true);
    return;
  }
  if (!await ensureIsolation()) {
    return;
  }
  if (!bridgeURL) {
    const hostMode = byId("host-mode");
    hostMode.disabled = true;
    hostMode.textContent = "Host a multiplayer match (requires a bridge)";
  }

  const canTransferCanvas = typeof canvas.transferControlToOffscreen === "function";
  const webglAvailable = canTransferCanvas && supportsWebGL2();
  const webgpuAvailable = canTransferCanvas && supportsWebGPU();

  const invite = new URLSearchParams(location.search);
  let settings;
  try {
    const [savedSettings, bloodFolder, dukeFolder] = await Promise.all([
      remembered("settings"), remembered("folder-blood"), remembered("folder-duke"),
    ]);
    settings = savedSettings;
    for (const [name, folder] of [["blood", bloodFolder], ["duke", dukeFolder]]) {
      // Older launchers stored only the directory handle.
      folders.set(name, folder?.kind === "directory" ? {directory: folder, files: []} : folder);
    }
  } catch {
    showStatus(startStatus, "This browser could not restore saved folders and settings.", true);
  }

  const softwareOption = renderer.options[0];
  if (webglAvailable) {
    renderer.add(new Option("WebGL 2 (hardware)", "webgl"), softwareOption);
  }
  if (await webgpuAvailable) {
    renderer.add(new Option("WebGPU (experimental)", "webgpu"), softwareOption);
  }
  renderer.value = webglAvailable ? "webgl" : "software";

  const initialGame = invite.get("game") ?? settings?.game;
  if (Object.hasOwn(gameModules, initialGame)) {
    game.value = initialGame;
  }
  if (settings) {
    if (Array.from(renderer.options).some(option => option.value === settings.renderer)) {
      renderer.value = settings.renderer;
    }
    const {width, height} = settings;
    if (Number.isInteger(width) && width >= 640 && width <= 10240 &&
        Number.isInteger(height) && height >= 480 && height <= 4320) {
      const savedResolution = width + "x" + height;
      if (!Array.from(resolution.options).some(option => option.value === savedResolution)) {
        resolution.add(new Option(width + " × " + height + " (saved)", savedResolution));
      }
      resolution.value = savedResolution;
    }
  }
  if (invite.has("join")) {
    try {
      const address = invite.get("join").trim();
      if (address.includes("://")) {
        joinURL.value = parseJoinURL(address);
      } else {
        const target = parseNativeAddress(address);
        joinURL.value = target.address + ":" + target.port;
        bridgeInvite = invite.get("via") === "udp-bridge";
      }
      mode.value = "join";
    } catch (error) {
      showStatus(startStatus, error.message, true);
    }
  }
  showFolder();
  updateMode();
  controls.disabled = false;
  void refreshServers();
}

byId("pick-folder").addEventListener("click", pickFolder);
pickMissingFiles.addEventListener("click", () => missingFilesInput.click());
missingFilesInput.addEventListener("change", importMissingFiles);
byId("refresh-servers").addEventListener("click", refreshServers);
game.addEventListener("change", () => {
  if (missingFilesSelection) {
    clearMissingFilesSelection();
    showStatus(startStatus, "");
  }
  showFolder();
  selectEndpoint("");
  updateMode();
  void refreshServers();
});
renderer.addEventListener("change", () => {
  const selectedRenderer = renderer.value;
  void remember("settings", settings => ({...settings, renderer: selectedRenderer}))
    .catch(error => console.warn("Could not remember the browser renderer.", error));
});
mode.addEventListener("change", () => {
  updateMode();
  if (mode.value === "join") {
    void refreshServers();
  }
});
joinURL.addEventListener("input", () => {
  bridgeInvite = false;
  for (const button of servers.querySelectorAll("button")) {
    button.setAttribute("aria-pressed", String(button.dataset.endpoint === joinURL.value));
  }
});
byId("launch-form").addEventListener("submit", launch);
returnButton.addEventListener("click", () => location.reload());
canvas.addEventListener("contextmenu", event => event.preventDefault());
canvas.addEventListener("keydown", event => {
  // Keep the game focused in place while Home still bubbles to SDL.
  if (event.code === "Home") {
    event.preventDefault();
  }
});
canvas.addEventListener("click", () => canvas.focus());
byId("copy-invite").addEventListener("click", async () => {
  const field = byId("invite-url");
  try {
    await navigator.clipboard.writeText(field.value);
    showStatus(gameStatus, "Invite link copied.");
  } catch {
    field.select();
  }
});

void initialize();
