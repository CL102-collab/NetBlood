import {createBrowserAudio} from "./audio.js";
import {loadGameFiles, remember, remembered} from "./game-files.js";

const byId = id => document.getElementById(id);
const launcher = byId("launcher");
const controls = byId("launch-controls");
const game = byId("game");
const renderer = byId("renderer");
const resolution = byId("resolution");
const mode = byId("mode");
const folderName = byId("folder-name");
const joinControls = byId("join-controls");
const joinURL = byId("join-url");
const servers = byId("servers");
const serverStatus = byId("server-status");
const startStatus = byId("start-status");
const stage = byId("game-stage");
const gameStatus = byId("game-status");
const canvas = byId("canvas");
const returnButton = byId("return-to-launcher");

const gameModules = {
  blood: "./build/nblood.mjs",
  duke: "./build/rednukem.mjs",
};
const folders = new Map();
const defaultGamePort = 23513;
let directoryRequest;
let directNative = false;
let hostedGame;

function showStatus(element, message, error = false) {
  element.textContent = message;
  element.dataset.error = String(error);
}

function showFolder() {
  folderName.textContent = folders.get(game.value)?.name ?? "No folder selected";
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
    return parseJoinURL(input);
  }
  if (!directNative) {
    throw new Error(directoryRequest
      ? "Wait for the server list to load, then try the native address again."
      : "Open the local NetBlood browser launcher to join a native address, or enter a WebSocket URL.");
  }

  const target = parseNativeAddress(input);
  const endpoint = new URL("/net/udp", location.origin);
  endpoint.protocol = location.protocol === "https:" ? "wss:" : "ws:";
  endpoint.search = new URLSearchParams({
    mode: "join", game: selectedGame, address: target.address, port: target.port,
  });
  return endpoint.href;
}

function updateJoinLabel() {
  byId("join-label").textContent = directNative ? "Server address" : "Server WebSocket URL";
  joinURL.placeholder = directNative ? "192.168.1.20:23513" : "wss://server.example/net/play";
  byId("join-hint").hidden = !directNative;
}

function selectEndpoint(endpoint) {
  joinURL.value = endpoint;
  for (const button of servers.querySelectorAll("button")) {
    button.setAttribute("aria-pressed", String(button.dataset.endpoint === endpoint));
  }
}

async function refreshServers() {
  directoryRequest?.abort();
  const request = new AbortController();
  directoryRequest = request;
  const selectedGame = game.value;
  servers.replaceChildren();
  showStatus(serverStatus, "Loading servers…");

  try {
    const url = new URL("/net/servers", location.origin);
    url.searchParams.set("game", selectedGame);
    const response = await fetch(url, {signal: request.signal, cache: "no-store"});
    if (!response.ok) {
      throw new Error("Server list request failed.");
    }

    const listing = await response.json();
    if (request.signal.aborted) {
      return;
    }
    directNative = listing.directNative === true;
    updateJoinLabel();
    if (hostedGame) {
      showInvite(hostedGame.game, hostedGame.room);
    }

    for (const server of listing.servers) {
      let endpoint;
      try {
        if (typeof server.joinURL === "string" && server.joinURL) {
          endpoint = parseJoinURL(server.joinURL);
        } else if (directNative && server.hosting === "native" && typeof server.address === "string") {
          const target = parseNativeAddress(server.address + (server.port ? ":" + server.port : ""));
          endpoint = target.address + ":" + target.port;
        } else {
          continue;
        }
      } catch {
        continue;
      }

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
  const nativeTarget = room.address && room.port ? room.address + ":" + room.port : "";
  url.search = "";
  url.hash = "";
  url.searchParams.set("game", selectedGame);
  url.searchParams.set("join", (directNative || room.directNative === true) && nativeTarget
    ? nativeTarget : parseJoinURL(room.joinURL));
  let inviteURL = url.href;
  if (typeof room.inviteURL === "string") {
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
  const nativeAddress = byId("native-address");
  nativeAddress.hidden = !nativeTarget;
  nativeAddress.textContent = nativeTarget ? "Native players can join at " + nativeTarget : "";
  byId("invite").hidden = false;
}

async function pickFolder() {
  const selectedGame = game.value;
  try {
    const handle = await window.showDirectoryPicker({id: "netblood-" + selectedGame, mode: "readwrite"});
    folders.set(selectedGame, handle);
    showStatus(startStatus, "");
    try {
      await remember("folder-" + selectedGame, handle);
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
  const handle = folders.get(selectedGame);
  if (!handle) {
    showStatus(startStatus, "Choose the game data folder first.", true);
    byId("pick-folder").focus();
    return;
  }

  const [width, height] = resolution.value.split("x").map(Number);
  const settings = {game: selectedGame, renderer: renderer.value, width, height};
  const bpp = settings.renderer === "webgl" ? 32 : 8;
  const args = ["-usecwd", "-web-video", [settings.width, settings.height, bpp].join("x")];
  let endpoint;
  let browserAudio;
  let saves;
  let saveTimer;
  let ended = false;
  let saveFailed = false;
  const gameHint = "Click the game to capture keyboard and mouse.";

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
    browserAudio?.close();
    hostedGame = undefined;
    byId("invite").hidden = true;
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
      endpoint = joinEndpoint(joinURL.value, selectedGame);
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
    if (await handle.requestPermission({mode: "readwrite"}) !== "granted") {
      throw new Error("Allow read and write access to the selected game folder.");
    }
    void remember("settings", settings).catch(error => console.warn("Could not remember browser settings.", error));
    showStatus(startStatus, "Reading game data…");
    const moduleURL = new URL(gameModules[selectedGame], import.meta.url);
    // Bypass engine files cached by bundles that predate no-store.
    moduleURL.searchParams.set("v", "3");
    const [files, module] = await Promise.all([loadGameFiles(selectedGame, handle), import(moduleURL.href)]);

    showStatus(startStatus, "Starting the game…");
    canvas.width = settings.width;
    canvas.height = settings.height;
    stage.hidden = false;

    await module.default({
      canvas,
      arguments: args,
      locateFile: name => new URL(name + moduleURL.search, moduleURL).href,
      mainScriptUrlOrBlob: moduleURL.href,
      browserAudio,
      netbloodNetwork: {
        game: selectedGame,
        baseURL: location.origin,
        joinURL: endpoint,
        onHosted: room => {
          if (ended || !room) {
            hostedGame = undefined;
            byId("invite").hidden = true;
          } else {
            hostedGame = {game: selectedGame, room};
            showInvite(selectedGame, room);
          }
        },
      },
      preRun: [runtime => {
        saves = files.mount(runtime.FS);
        saveTimer = setInterval(saveWhilePlaying, 1000);
        document.addEventListener("visibilitychange", saveWhilePlaying);
      }],
      onExit: code => void finish(code === 0 ? "Game ended." : "Game exited with code " + code + ".", code !== 0),
      onAbort: error => void finish("The game stopped. " + error, true),
    });

    launcher.hidden = true;
    if (!ended) {
      canvas.focus();
    }
  } catch (error) {
    if (!stage.hidden) {
      launcher.hidden = true;
      await finish("The game could not start. " + error.message, true);
    } else {
      browserAudio?.close();
      controls.disabled = false;
      showStatus(startStatus, error.message, true);
    }
  }
}

async function initialize() {
  if (!window.showDirectoryPicker) {
    showStatus(startStatus, "Open in desktop Chrome or Edge to select a writable game folder.", true);
    return;
  }
  if (!crossOriginIsolated) {
    showStatus(startStatus, "The threaded build requires HTTPS or localhost with cross-origin isolation enabled.", true);
    return;
  }

  const invite = new URLSearchParams(location.search);
  let settings;
  try {
    const [savedSettings, bloodFolder, dukeFolder] = await Promise.all([
      remembered("settings"), remembered("folder-blood"), remembered("folder-duke"),
    ]);
    settings = savedSettings;
    folders.set("blood", bloodFolder);
    folders.set("duke", dukeFolder);
  } catch {
    showStatus(startStatus, "This browser could not restore saved folders and settings.", true);
  }

  const initialGame = invite.get("game") ?? settings?.game;
  if (Object.hasOwn(gameModules, initialGame)) {
    game.value = initialGame;
  }
  if (settings) {
    renderer.value = settings.renderer;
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
byId("refresh-servers").addEventListener("click", refreshServers);
game.addEventListener("change", () => {
  showFolder();
  selectEndpoint("");
  updateMode();
  void refreshServers();
});
mode.addEventListener("change", () => {
  updateMode();
  if (mode.value === "join") {
    void refreshServers();
  }
});
joinURL.addEventListener("input", () => {
  for (const button of servers.querySelectorAll("button")) {
    button.setAttribute("aria-pressed", String(button.dataset.endpoint === joinURL.value));
  }
});
byId("launch-form").addEventListener("submit", launch);
returnButton.addEventListener("click", () => location.reload());
canvas.addEventListener("contextmenu", event => event.preventDefault());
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
