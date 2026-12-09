const PERSISTED = ["config.toml", "scores.db"];
const SYNC_MS = 10000;

function copyFile(from, to) {
    if (FS.analyzePath(from).exists) FS.writeFile(to, FS.readFile(from));
}

function persistSave() {
    PERSISTED.forEach((name) => copyFile("/" + name, "/persist/" + name));
    FS.syncfs(false, (err) => err && console.warn("persist: save failed", err));
}

Module.preRun = Module.preRun || [];
Module.preRun.push(() => {
    FS.mkdir("/persist");
    FS.mount(IDBFS, {}, "/persist");
    addRunDependency("persist");
    FS.syncfs(true, (err) => {
        if (err) console.warn("persist: load failed", err);
        else
            PERSISTED.forEach((name) =>
                copyFile("/persist/" + name, "/" + name),
            );
        if (!FS.analyzePath("/config.toml").exists)
            FS.writeFile("/config.toml", '[paths]\nskin = "PyTaikoGreen"\n');
        removeRunDependency("persist");
        setInterval(persistSave, SYNC_MS);
        document.addEventListener(
            "visibilitychange",
            () => document.hidden && persistSave(),
        );
        window.addEventListener("pagehide", persistSave);
    });
});
