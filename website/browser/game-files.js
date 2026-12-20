const gameRoot = "/game";
const configRoot = gameRoot + "/.config";
const requiredFiles = {
  blood: ["blood.rff", "sounds.rff"],
  duke: ["duke3d.grp"],
};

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

async function readFiles(directory, prefix = "", ignoreConfig = false, entries = []) {
  for await (const [name, handle] of directory.entries()) {
    if (ignoreConfig && !prefix && name === ".config") {
      continue;
    }

    const path = prefix + name;
    if (handle.kind === "directory") {
      entries.push({path, kind: "directory"});
      await readFiles(handle, path + "/", false, entries);
    } else {
      const file = await handle.getFile();
      entries.push({path, kind: "file", data: new Uint8Array(await file.arrayBuffer())});
    }
  }
  return entries;
}

export async function loadGameFiles(game, directory) {
  const names = new Set();
  for await (const [name, handle] of directory.entries()) {
    if (handle.kind === "file") {
      names.add(name.toLowerCase());
    }
  }

  const missing = requiredFiles[game].filter(name => !names.has(name));
  if (missing.length) {
    throw new Error("Choose the folder containing " + missing.join(", ") + ".");
  }

  const config = await directory.getDirectoryHandle(".config", {create: true});
  const gameFiles = await readFiles(directory, "", true);
  const configFiles = await readFiles(config);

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
      return new GameSaves(fs, config);
    },
  };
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
  constructor(fs, directory) {
    this.fs = fs;
    this.directory = directory;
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
        const file = await parent.getFileHandle(name, {create: true});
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
    this.saved.delete(path);
  }
}
