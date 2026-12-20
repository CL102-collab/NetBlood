import assert from "node:assert/strict";
import {File} from "node:buffer";
import {readFile} from "node:fs/promises";
import {test} from "node:test";

const source = await readFile(new URL("../../website/browser/game-files.js", import.meta.url));
const {loadGameFiles, MissingGameFilesError} = await import("data:text/javascript;base64," + source.toString("base64"));

function file(name, contents) {
  return new File([contents], name);
}

function fileHandle(name, contents) {
  let data = file(name, contents);
  return {
    kind: "file",
    name,
    getFile: async () => data,
    async createWritable() {
      let updated;
      return {
        async write(contents) { updated = file(name, contents); },
        async close() { data = updated; },
      };
    },
  };
}

function directory(name, entries = [], {omitted = [], errors = new Map(), blockedWrites = []} = {}) {
  const handles = new Map(entries.map(handle => [handle.name, handle]));
  return {
    kind: "directory",
    name,
    lookups: [],
    async *entries() {
      for (const [name, handle] of handles) {
        if (!omitted.includes(name)) {
          yield [name, handle];
        }
      }
    },
    async getFileHandle(name, {create = false} = {}) {
      this.lookups.push(name);
      if (errors.has(name)) {
        throw errors.get(name);
      }
      if (create && blockedWrites.includes(name)) {
        throw new TypeError("Name is not allowed.");
      }
      if (create && !handles.has(name)) {
        handles.set(name, fileHandle(name, ""));
      }
      const handle = handles.get(name);
      if (!handle) {
        throw new DOMException("Missing file", "NotFoundError");
      }
      if (handle.kind !== "file") {
        throw new DOMException("Entry is a directory", "TypeMismatchError");
      }
      return handle;
    },
    async removeEntry(name) {
      if (!handles.delete(name)) {
        throw new DOMException("Missing entry", "NotFoundError");
      }
    },
    async getDirectoryHandle(name, {create = false} = {}) {
      if (!handles.has(name) && create) {
        handles.set(name, directory(name));
      }
      const handle = handles.get(name);
      if (!handle) {
        throw new DOMException("Missing directory", "NotFoundError");
      }
      return handle;
    },
  };
}

function memoryFileSystem() {
  const entries = new Map();
  let stamp = 0;
  return {
    mkdirTree() {},
    chdir() {},
    readdir(path) {
      return [...entries.keys()].filter(file => file.slice(0, file.lastIndexOf("/")) === path)
        .map(file => file.slice(path.length + 1));
    },
    lstat(path) {
      const {data, time} = entries.get(path);
      return {mode: 1, ino: 1, size: data.length, mtime: time, ctime: time};
    },
    isDir: () => false,
    isFile: () => true,
    readFile: path => entries.get(path)?.data,
    writeFile(path, contents) {
      const data = typeof contents === "string" ? new TextEncoder().encode(contents) : contents;
      entries.set(path, {data, time: new Date(++stamp)});
    },
    unlink: path => entries.delete(path),
  };
}

async function mount(game, directory, supplemental) {
  const files = new Map();
  const data = await loadGameFiles(game, directory, supplemental);
  data.mount({
    mkdirTree() {},
    chdir() {},
    readdir: () => [],
    writeFile: (path, data) => files.set(path, new TextDecoder().decode(data)),
  });
  return files;
}

test("uses case-insensitive directory entries and preserves subfolders", async () => {
  const root = directory("Duke", [
    fileHandle("Duke3D.GrP", "from the selected folder"),
    directory("addons", [fileHandle("test.map", "nested map")]),
  ]);
  const files = await mount("duke", root, [file("DUKE3D.GRP", "supplemental copy")]);
  assert.deepEqual(root.lookups, []);
  assert.deepEqual([...files], [
    ["/game/Duke3D.GrP", "from the selected folder"],
    ["/game/addons/test.map", "nested map"],
  ]);
});

test("mounts required files found by direct lookup after a directory omits them", async () => {
  const root = directory("Duke", [fileHandle("DUKE3D.GRP", "game data")], {omitted: ["DUKE3D.GRP"]});
  const files = await mount("duke", root, [file("duke3d.grp", "supplemental copy")]);
  assert.deepEqual(root.lookups, ["duke3d.grp", "DUKE3D.GRP"]);
  assert.deepEqual([...files], [["/game/DUKE3D.GRP", "game data"]]);
});

test("accepts a user-selected required file when browser lookup blocks its name", async () => {
  const blocked = new TypeError("Failed to execute 'getFileHandle' on 'FileSystemDirectoryHandle': Name is not allowed.");
  const root = directory("Blood", [fileHandle("BLOOD.RFF", "game"), fileHandle("SOUNDS.RFF", "sound")], {
    errors: new Map([["blood.ini", blocked], ["BLOOD.INI", blocked]]),
  });
  await assert.rejects(loadGameFiles("blood", root), error => {
    assert.ok(error instanceof MissingGameFilesError);
    assert.deepEqual(error.files, ["blood.ini"]);
    return true;
  });
  const files = await mount("blood", root, [file("Blood.INI", "episode data"), file("extra.cfg", "unrelated")]);
  assert.deepEqual([...files], [
    ["/game/BLOOD.RFF", "game"],
    ["/game/SOUNDS.RFF", "sound"],
    ["/game/Blood.INI", "episode data"],
  ]);
});

test("reports the selected folder and missing file after unsuccessful lookup", async () => {
  const root = directory("Wrong folder", [directory("duke3d.grp")]);
  await assert.rejects(loadGameFiles("duke", root, [file("../duke3d.grp", "not a required filename")]), error => {
    assert.ok(error instanceof MissingGameFilesError);
    assert.deepEqual(error.files, ["duke3d.grp"]);
    assert.match(error.message, /duke3d\.grp in “Wrong folder”/);
    return true;
  });
});

test("preserves access denials and unexpected lookup failures", async () => {
  for (const error of [new DOMException("Denied by browser", "NotAllowedError"), new TypeError("Unexpected lookup failure")]) {
    const root = directory("Duke", [], {errors: new Map([["duke3d.grp", error]])});
    await assert.rejects(loadGameFiles("duke", root, [file("duke3d.grp", "game data")]), actual => actual === error);
  }
});

test("writes portable preferences alongside save files and reloads them under the engine's names", async () => {
  const names = ["nblood.cfg", "nblood_cvars.cfg", "rednukem.cfg", "settings.cfg"];
  const config = directory(".config", [fileHandle("rednukem.cfg", "legacy settings")], {blockedWrites: names});
  const root = directory("Duke", [fileHandle("DUKE3D.GRP", "game data"), config]);
  const fs = memoryFileSystem();
  const saves = (await loadGameFiles("duke", root)).mount(fs);
  const contents = (fs, name) => new TextDecoder().decode(fs.readFile("/game/.config/" + name));
  assert.equal(contents(fs, "rednukem.cfg"), "legacy settings");

  for (const name of [...names, "save0000.esv"]) {
    fs.writeFile("/game/.config/" + name, "new " + name);
  }
  await saves.flush();
  assert.equal(await (await (await config.getFileHandle("rednukem.cfg")).getFile()).text(), "legacy settings");
  assert.equal(await (await (await config.getFileHandle("save0000.esv")).getFile()).text(), "new save0000.esv");

  const restarted = memoryFileSystem();
  const restartedSaves = (await loadGameFiles("duke", root)).mount(restarted);
  for (const name of names) {
    assert.equal(await (await (await config.getFileHandle(name + ".txt")).getFile()).text(), "new " + name);
    assert.equal(contents(restarted, name), "new " + name);
    assert.equal(restarted.readFile("/game/.config/" + name + ".txt"), undefined);
  }

  restarted.unlink("/game/.config/rednukem.cfg");
  await restartedSaves.flush();
  for (const name of ["rednukem.cfg", "rednukem.cfg.txt"]) {
    await assert.rejects(config.getFileHandle(name), {name: "NotFoundError"});
  }
});
