const PERSISTED = Object.entries({
    "/config.toml": "config.toml",
    "/scores.db": "scores.db",
    "/scores_gen3.db": "scores_gen3.db",
    "/Songs/14 Favorites/song_list.txt": "favorites.txt",
    "/Songs/15 Recently Played/song_list.txt": "recently_played.txt",
});
const SYNC_MS = 10000;
const SONG_MANIFEST = "https://yataidon-hiroba.tjadataba.se/song_manifest";
const DEFAULT_CONFIG = `[paths]\nskin = "PyTaikoGreen"\ntja_path = [ 'Songs', '${SONG_MANIFEST}' ]\n`;

function copyFile(from, to) {
    if (!FS.analyzePath(from).exists) return;
    FS.mkdirTree(to.slice(0, to.lastIndexOf("/")));
    FS.writeFile(to, FS.readFile(from));
}

function persistSave() {
    PERSISTED.forEach(([file, name]) => copyFile(file, "/persist/" + name));
    FS.syncfs(false, (err) => err && console.warn("persist: save failed", err));
}

function addSongManifest() {
    if (localStorage.getItem("songManifestAdded")) return;
    localStorage.setItem("songManifestAdded", "1");
    const config = FS.readFile("/config.toml", { encoding: "utf8" });
    if (config.includes(SONG_MANIFEST)) return;
    const withList = config.replace(
        /^(tja_path = \[.*?)\s*\]$/m,
        `$1, '${SONG_MANIFEST}' ]`,
    );
    const updated =
        withList !== config
            ? withList
            : config.replace(
                  /^\[paths\]$/m,
                  `[paths]\ntja_path = [ 'Songs', '${SONG_MANIFEST}' ]`,
              );
    FS.writeFile("/config.toml", updated);
}

if (!Module.replayId) {
    Module.preRun = Module.preRun || [];
    Module.preRun.push(() => {
        FS.mkdir("/persist");
        FS.mount(IDBFS, {}, "/persist");
        FS.mkdirTree("/cache/songs");
        FS.mount(IDBFS, {}, "/cache/songs");
        addRunDependency("persist");
        FS.syncfs(true, (err) => {
            if (err) {
                console.warn("persist: load failed", err);
                showNotice(
                    "Saved data could not be read. Nothing will be saved in this session.",
                );
            } else
                PERSISTED.forEach(([file, name]) =>
                    copyFile("/persist/" + name, file),
                );
            if (FS.analyzePath("/config.toml").exists) addSongManifest();
            else FS.writeFile("/config.toml", DEFAULT_CONFIG);
            removeRunDependency("persist");
            if (err) return;
            setInterval(persistSave, SYNC_MS);
            document.addEventListener(
                "visibilitychange",
                () => document.hidden && persistSave(),
            );
            window.addEventListener("pagehide", persistSave);
        });
    });
}
