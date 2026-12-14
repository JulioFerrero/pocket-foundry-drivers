# Pocket Foundry drivers

The drivers [Pocket Foundry](https://github.com/JulioFerrero/pocket-foundry) downloads. The app itself only has the
phone's own driver. When it starts, and before a game, it reads this repository's catalog, picks the driver for the
phone's GPU and downloads it, or the CPU driver when none works.

Every driver here is built from source by this repository's CI, in the app's own build container, so it links
against what the app ships. Nobody uploads a file.

## The drivers

The app also has the phone's own driver, which isn't here. Each driver's JSON in `drivers/` has the rest.

| Driver | What it is | For | Made by |
|---|---|---|---|
| Zink + Turnip | Vulkan, through Zink | Adreno 6xx and newer | Mesa, MIT |
| Freedreno | OpenGL | Adreno 6xx and newer | Mesa, MIT |
| PanVK-kbase 26.3.1 | Vulkan, through Zink | Mali-G615; other Bifrost and Valhall Malis can try it | zenithblue, MIT |
| PanVK-kbase 0.1.0 RC3 | Vulkan, through Zink | Mali-G77, G78; other Valhall Malis can try it | zenithblue, MIT |
| PanVK 1.2.9 | Vulkan, through Zink | Mali-G76, built for the Huawei P40; other Bifrost Malis can try it | soulexit, MIT |
| RADV for Xclipse 1.9.0 RC1 | Vulkan, through Zink | Samsung Xclipse 530 to 960 | JimVulkan, MIT |
| CPU | OpenGL on the processor (llvmpipe) | Any GPU, when no other driver starts | Mesa, MIT |
| Phone's OpenGL ES (MobileGlues 2.3.0) | The phone's own OpenGL ES, through MobileGlues | Any GPU: first on the Mali-G52, G57, G610 and G710 and on GPUs without Vulkan 1.1, and the one every phone falls back on before the CPU | MobileGL-Dev, LGPL-2.1 |
| LTW, testing | The phone's own OpenGL ES, through LTW | Adreno | MojoLauncher, LGPL-3.0 |

A testing driver is listed in the app only after a long press on the driver screen's title.

## Adding a driver

Open a pull request with one JSON in `drivers/`. CI builds it and checks that every library it links is in the
app's runtime. Once merged, it's released and joins the catalog.

| Field | |
|---|---|
| `name`, `about`, `madeBy`, `licence` | What the app shows |
| `kind` | `vulkan`: a Vulkan driver the game reaches through Zink. `opengl`: a whole Mesa OpenGL driver. `cpu`: a whole Mesa that draws on the processor, for any GPU; app versions before 0.8.17-beta.10 skip it. `gles`: MobileGlues, which turns the game's OpenGL into the phone's own OpenGL ES, for any GPU, built by `build/gles.sh` with the shim in `gles/`; app versions before 0.8.18-beta.2 skip it. `ltw`: the same through MojoLauncher's LTW instead of MobileGlues, also built by `build/gles.sh`; app versions before 0.9.7-beta.11 skip it |
| `testing` | `true`: not for players yet. The app lists it only after a long press on the driver screen's title, and never picks it by itself |
| `version` | Shown instead of the Mesa version, for forks with their own |
| `builtFor` | The phone it was made for, if it was made for one |
| `for` | The GPUs it's for, as the app shows them: `Adreno 6xx and newer` |
| `gpus` | The same GPUs as Android names them, to match the phone's: `*Adreno (TM) 7*`, `*Mali-G76*`. Start and end with `*`: on some phones Android wraps the name, as in `ANGLE ((Samsung Xclipse 540) on Vulkan 1.3.279)`. A driver for any GPU lists the ones it comes first on, ahead of Phone's Vulkan: MobileGlues where it played better (Mali-G52, G57, G610, G710) |
| `family` | GPUs it might work on: they see it under To try |
| `android` | `{"min": 12}`: the oldest Android it runs on |
| `priority` | Lower comes first when several fit a GPU |
| `env` | Set whenever it draws |
| `settings` | Checkboxes in the app: `{"id", "label", "about", "env"}` |
| `compression` | `cpu` where the game's texture compressor fails on it |
| `tested` | Phones it ran on: `phone`, `gpu`, `android`, the driver's `version`, `result`, `fps`, `app`, `date`, `link` |
| `source` | `{"git", "ref"}`: a repository and a commit or tag |
| `build` | `packages` to install, `prepare` steps the source needs, `mesa` (where Mesa's tree ends up), `patches` from `patches/`, Meson `options`, `licences` to ship. A `gles` or `ltw` driver has `cmake`, the folder of its CMake project, instead of `mesa` and `options`, and `library` when the file it builds isn't `libmobileglues.so` |

A change to `tested`, `about` or the other shown fields only updates the catalog. A change to `kind`, `source`,
`build` or the patches builds the driver again.

## Betas

A new version goes first to the players who turned on Beta drivers: copy `drivers/<id>.json` to
`drivers/<id>.beta.json` and change its `source`, `version` or `build`. CI builds it and the catalog gives it as the
driver's `beta`; app versions before 0.9.7-beta.2 ignore it. To give it to everyone, rename it over
`drivers/<id>.json`: it was released under the driver's id, so nothing is built again and the phones that have it don't
download it again. To drop it, delete it.

## Fixes

`fixes/` holds settings some drivers need on some phones, like the Adreno 740's on Android 16. The app applies them
by itself: `drivers`, `gpus`, `android` and the `env` to set.

## The catalog

`catalog.json` in the [catalog release](https://github.com/JulioFerrero/pocket-foundry-drivers/releases/tag/catalog),
made by CI from every JSON here and signed (`catalog.json.sig`, ECDSA P-256 with SHA-256). The app trusts only a
catalog signed with the key it was built with, and checks each download against the SHA-256 there.

The scripts here are GPL-3.0, like the app. Each driver keeps its own licence, which its package carries.
