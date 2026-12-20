const gameRoot = "/game";
const configRoot = gameRoot + "/.config";
// Chromium can block local .cfg files on Windows. Store the games' own
// preferences as text files while keeping their original names in MEMFS.
const preferenceFiles = new Set(["nblood.cfg", "nblood_cvars.cfg", "rednukem.cfg", "settings.cfg"]);
const requiredFiles = {
  blood: ["blood.rff", "sounds.rff", "blood.ini"],
  duke: ["duke3d.grp"],
};

export class MissingGameFilesError extends Error {
  constructor(directory, files) {
    super(`Could not find ${files.join(", ")} in “${directory.name}”. Choose the extracted game data folder.`);
    this.name = "MissingGameFilesError";
    this.files = files;
  }
}

let databasePromise;

function openDatabase() {
  if (!databasePromise) {
    databasePromise = new Promise((resolve, reject) => {
      const request = indexedDB.open("netblood-browser", 1);
      request.onupgradeneeded = () => request.result.createObjectStore("launcher");
      request.onsuccess = () => resolve(request.result);
      request.onerror = () => reject(request.error);
    });
  }
  return databasePromise;
}

export async function remembered(key) {
  const database = await openDatabase();
  return new Promise((resolve, reject) => {
    const request = database.transaction("launcher").objectStore("launcher").get(key);
    request.onsuccess = () => resolve(request.result);
    request.onerror = () => reject(request.error);
  });
}

export async function remember(key, valueOrUpdate) {
  const database = await openDatabase();
  return new Promise((resolve, reject) => {
    const transaction = database.transaction("launcher", "readwrite");
    transaction.oncomplete = () => resolve();
    transaction.onabort = () => reject(transaction.error);
    const store = transaction.objectStore("launcher");
    if (typeof valueOrUpdate === "function") {
      const request = store.get(key);
      request.onsuccess = () => store.put(valueOrUpdate(request.result), key);
    } else {
      store.put(valueOrUpdate, key);
    }
  });
}

async function readFiles(handles, prefix = "", ignoreConfig = false, entries = []) {
  for await (const [name, handle] of handles) {
    if (ignoreConfig && !prefix && name === ".config") {
      continue;
    }

    const path = prefix + name;
    if (handle.kind === "directory") {
      entries.push({path, kind: "directory"});
      await readFiles(handle.entries(), path + "/", false, entries);
    } else {
      const file = await handle.getFile();
      entries.push({path, kind: "file", data: new Uint8Array(await file.arrayBuffer())});
    }
  }
  return entries;
}

async function findGameFile(directory, name) {
  for (const spelling of [name, name.toUpperCase()]) {
    try {
      return await directory.getFileHandle(spelling);
    } catch (error) {
      // Chromium can omit a required file from a directory's entries and reject its name on lookup.
      const blockedName = error.name === "TypeError" && /\bName is not allowed\.?$/.test(error.message);
      if (!blockedName && error.name !== "NotFoundError" && error.name !== "TypeMismatchError") {
        throw error;
      }
    }
  }
  return null;
}

async function getGameFileHandles(game, directory, supplementalFiles) {
  const handles = new Map();
  const names = new Set();
  for await (const [name, handle] of directory.entries()) {
    handles.set(name, handle);
    if (handle.kind === "file") {
      names.add(name.toLowerCase());
    }
  }

  const supplemental = new Map(Array.from(supplementalFiles, file => [file.name.toLowerCase(), file]));
  const missing = [];
  for (const name of requiredFiles[game]) {
    if (names.has(name)) {
      continue;
    }
    const handle = await findGameFile(directory, name);
    const file = supplemental.get(name);
    if (handle) {
      handles.set(handle.name, handle);
    } else if (file) {
      handles.set(file.name, {kind: "file", getFile: () => file});
    } else {
      missing.push(name);
    }
  }
  return {handles, missing};
}

export async function loadGameFiles(game, directory, supplementalFiles = []) {
  const {handles, missing} = await getGameFileHandles(game, directory, supplementalFiles);
  if (missing.length) {
    throw new MissingGameFilesError(directory, missing);
  }

  const config = await directory.getDirectoryHandle(".config", {create: true});
  const gameFiles = await readFiles(handles, "", true);
  const {configFiles, legacyPreferences} = await readConfigFiles(config);

  return {
    mount(fs) {
      fs.mkdirTree(configRoot);
      for (const [root, entries] of [[gameRoot, gameFiles], [configRoot, configFiles]]) {
        for (const entry of entries) {
          const path = root + "/" + entry.path;
          if (entry.kind === "directory") {
            fs.mkdirTree(path);
          } else {
            fs.writeFile(path, entry.data, {canOwn: true});
          }
        }
        entries.length = 0;
      }

      fs.chdir(configRoot);
      return new GameSaves(fs, config, legacyPreferences);
    },
  };
}

async function readConfigFiles(directory) {
  const files = new Map();
  const legacyPreferences = new Set();
  for (const entry of await readFiles(directory.entries())) {
    const preference = entry.path.endsWith(".txt") ? entry.path.slice(0, -4) : "";
    if (entry.kind === "file" && preferenceFiles.has(preference)) {
      files.set(preference, {...entry, path: preference});
    } else {
      if (entry.kind === "file" && preferenceFiles.has(entry.path)) {
        legacyPreferences.add(entry.path);
      }
      if (!files.has(entry.path)) {
        files.set(entry.path, entry);
      }
    }
  }
  return {configFiles: [...files.values()], legacyPreferences};
}

function scan(fs, parent = "", entries = new Map()) {
  const directory = parent ? configRoot + "/" + parent : configRoot;
  for (const name of fs.readdir(directory)) {
    if (name === "." || name === "..") {
      continue;
    }

    const path = parent ? parent + "/" + name : name;
    const stat = fs.lstat(configRoot + "/" + path);
    if (fs.isDir(stat.mode)) {
      entries.set(path, {kind: "directory"});
      scan(fs, path, entries);
    } else if (fs.isFile(stat.mode)) {
      const version = [stat.ino, stat.size, stat.mtime.getTime(), stat.ctime.getTime()].join(":");
      entries.set(path, {kind: "file", version});
    }
  }
  return entries;
}

async function resolveDirectory(root, parts, create = false) {
  let directory = root;
  for (const name of parts) {
    directory = await directory.getDirectoryHandle(name, {create});
  }
  return directory;
}

class GameSaves {
  constructor(fs, directory, legacyPreferences) {
    this.fs = fs;
    this.directory = directory;
    this.legacyPreferences = legacyPreferences;
    this.saved = scan(fs);
    this.pending = null;
  }

  get syncing() {
    return this.pending !== null;
  }

  flush() {
    const previous = this.pending ?? Promise.resolve();
    const pending = previous.catch(() => {}).then(() => this.writeChanges());
    this.pending = pending;
    return pending.finally(() => {
      if (this.pending === pending) {
        this.pending = null;
      }
    });
  }

  async writeChanges() {
    const current = scan(this.fs);
    const writes = [];
    for (const [path, entry] of current) {
      const saved = this.saved.get(path);
      if (entry.kind !== saved?.kind || entry.version !== saved?.version) {
        const data = entry.kind === "file" ? this.fs.readFile(configRoot + "/" + path) : undefined;
        writes.push({path, entry, data});
      }
    }

    const removals = [...this.saved.keys()].sort((first, second) => second.length - first.length);
    const replacements = new Set(removals.filter(path => current.has(path) && current.get(path).kind !== this.saved.get(path).kind));
    for (const path of removals) {
      let related = path;
      while (related && !replacements.has(related)) {
        related = related.includes("/") ? related.slice(0, related.lastIndexOf("/")) : "";
      }
      if (related) {
        await this.remove(path);
      }
    }

    for (const {path, entry, data} of writes) {
      const parts = path.split("/");
      if (entry.kind === "directory") {
        await resolveDirectory(this.directory, parts, true);
      } else {
        const name = parts.pop();
        const parent = await resolveDirectory(this.directory, parts, true);
        const file = await parent.getFileHandle(preferenceFiles.has(path) ? name + ".txt" : name, {create: true});
        const writable = await file.createWritable();
        try {
          await writable.write(data);
          await writable.close();
        } catch (error) {
          await writable.abort().catch(() => {});
          throw error;
        }
      }
      this.saved.set(path, entry);
    }

    for (const path of removals) {
      if (!current.has(path) && this.saved.has(path)) {
        await this.remove(path);
      }
    }
  }

  async remove(path) {
    if (this.saved.get(path).kind === "file" && preferenceFiles.has(path)) {
      if (this.legacyPreferences.has(path)) {
        await this.removeStored(path);
        this.legacyPreferences.delete(path);
      }
      await this.removeStored(path + ".txt");
    } else {
      await this.removeStored(path);
    }
    this.saved.delete(path);
  }

  async removeStored(path) {
    const parts = path.split("/");
    const name = parts.pop();
    try {
      const parent = await resolveDirectory(this.directory, parts);
      await parent.removeEntry(name);
    } catch (error) {
      if (error.name !== "NotFoundError") {
        throw error;
      }
    }
  }
}
