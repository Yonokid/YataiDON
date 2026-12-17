(() => {
    const HIROBA = "https://yataidon-hiroba.tjadataba.se";
    const MODELS = "/Skins/PyTaikoGreen/Models/";

    function writeFile(path, data) {
        FS.mkdirTree(path.slice(0, path.lastIndexOf("/")));
        FS.writeFile(path, data);
    }

    async function download(url) {
        const response = await fetch(url);
        if (!response.ok) throw new Error(`${url}: HTTP ${response.status}`);
        return new Uint8Array(await response.arrayBuffer());
    }

    async function loadReplay(scoreId) {
        const response = await fetch(
            `${HIROBA}/replay_bundle?score_id=${encodeURIComponent(scoreId)}`,
        );
        if (!response.ok)
            throw new Error(`replay_bundle: HTTP ${response.status}`);
        const text = await response.text();
        const bundle = JSON.parse(text);

        const jobs = bundle.files.map((path) => [
            `/replay/song/${path}`,
            `${bundle.files_url}/${path.split("/").map(encodeURIComponent).join("/")}`,
        ]);
        const models = bundle.chara_is_costume
            ? [`cos/${bundle.chara_cos_index}.glb`]
            : [
                  `head/${bundle.chara_head_index}.glb`,
                  `body/${bundle.chara_body_index}.glb`,
              ];
        jobs.push(
            ...models.map((model) => [MODELS + model, `/costumes/${model}`]),
        );

        let done = 0;
        Module.setStatus(`Loading replay… 0 / ${jobs.length}`);
        await Promise.all(
            jobs.map(async ([path, url]) => {
                writeFile(path, await download(url));
                Module.setStatus(`Loading replay… ${++done} / ${jobs.length}`);
            }),
        );
        FS.writeFile("/config.toml", '[paths]\nskin = "PyTaikoGreen"\n');
        writeFile("/replay/replay.json", text);
    }

    if (Module.replayId) {
        Module.preRun = Module.preRun || [];
        Module.preRun.push(() => {
            addRunDependency("replay");
            loadReplay(Module.replayId).then(
                () => removeRunDependency("replay"),
                (err) => {
                    console.error("replay:", err);
                    Module.setStatus("This replay can't be played.");
                    Module.setStatus = () => {}; // keep it over the data package's progress
                },
            );
        });
    }
})();
