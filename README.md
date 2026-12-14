# Dead Cells Item Trainer

An external item-spawn trainer for **Dead Cells** (Steam, single-player). Pick any weapon, skill, shield, amulet or consumable, set its level, make it legendary, choose or roll affixes, and drop it at your character's feet.

> **Unofficial fan tool.** Not affiliated with or endorsed by Motion Twin, Evil Empire or Playdigious. Single-player/offline use only. Back up your save before using it.
>
> **Daily runs are blocked.** The trainer refuses to spawn anything in a Daily Challenge run, so it can't be used to cheat the leaderboard.

## Features

- Browse every droppable item with its in-game icon and name, filtered by category or search.
- **Hide locked items**: asks the game which items your save has unlocked.
- **Item level**: damage and effects scale with the game's own formulas.
- **Legendary** toggle: applies the legendary affix and the item's legendary bonus affixes.
- **Affixes**: roll them with the game's own loot generator, or pick them by hand. The list only shows affixes the game accepts for that item.
- **Quantity** (1–20) and a **🎲 Random item** button.
- Item names in any language the game ships (`-lang en|pt|de|es|fr|it|ru|ja|ko|zh|tr…`).

Nothing from the game is bundled. The trainer reads `res.pak` (item data, translations and icons) from your own installation at runtime.

## Requirements

- Dead Cells on **Steam**, Windows build (`deadcells.exe`). On Linux and Steam Deck, run it **with Proton**. The native Linux build is not supported.
- Windows 10/11, or Linux with Steam and Proton.
- Any modern browser (the UI is a local web page).

## Usage (Windows)

1. Download `DeadCellsTrainer.zip` from [Releases](../../releases) and extract it anywhere.
2. **Back up your save**. With Steam Cloud, the save lives in `Steam\userdata\<id>\588650\remote\`.
3. Start Dead Cells and **enter a run**. The trainer only works while your character is in a level, not in the main menu.
4. Run `DeadCellsTrainer.exe`. A console window opens, and so does `http://127.0.0.1:47777` in your browser.
5. Click **Connect to game**. The first connection takes about 7 s while the trainer scans the game's memory.
6. Select an item, configure it, and click **Spawn at player position**.

Antivirus software may flag the trainer because it injects a DLL into the game. That is expected for this kind of tool. You can build it yourself from source (see below).

### Command-line flags

| Flag | Default | Description |
|---|---|---|
| `-lang` | `en` | Language for item and affix names (any `lang/main.<lang>.mo` the game ships) |
| `-addr` | `127.0.0.1:47777` | UI address (falls back to a random port if busy) |
| `-game` | auto | Dead Cells folder (auto-detected from the running process) |
| `-no-browser` | off | Don't open the browser automatically |

## Usage (Linux / Steam Deck)

The game must run through Proton. In Steam, open **Dead Cells → Properties → Compatibility** and check *Force the use of a specific Steam Play compatibility tool*.

1. Extract the release zip. It includes `run-linux.sh`.
2. Start Dead Cells and enter a run.
3. Run:
   ```sh
   chmod +x run-linux.sh
   ./run-linux.sh                 # or: ./run-linux.sh path/to/DeadCellsTrainer.exe -- -lang pt
   ```
4. Open `http://127.0.0.1:47777` (the script tries `xdg-open`).

The script launches the trainer inside the game's Proton prefix, using the **same Proton build as the game**. It tries these in order:

1. `protontricks-launch`, native or Flatpak, if installed (recommended: `pipx install protontricks` or `flatpak install com.github.Matoking.protontricks`).
2. Calling Proton directly. It finds the Steam root, including Flatpak Steam, other Steam libraries, the game's `compatdata/588650` prefix and the Proton version listed in its `config_info`. Override with `PROTON=/path/to/proton` or `STEAM_ROOT=…` if needed.

> Linux support is **experimental**: injection and named pipes go through Wine. Please open an issue with `dctrainer.log` (it lives in the prefix's `%TEMP%`) if it fails.

## Building from source

Requirements: **Go ≥ 1.22** and a **32-bit MinGW** C compiler. The game is 32-bit, so the DLL and the injector are 32-bit too.

**Linux / macOS / WSL**
```sh
# Debian/Ubuntu: sudo apt install golang gcc-mingw-w64-i686
make            # -> dist/DeadCellsTrainer.exe
```

**Windows**: install [Go](https://go.dev/dl/) and [MSYS2](https://www.msys2.org/). Then, in an *MSYS2 MINGW32* shell:
```sh
pacman -S --needed make mingw-w64-i686-gcc
make DLL_CC=gcc
```

GitHub Actions builds every push. Pushing a `v*` tag publishes a release with `DeadCellsTrainer.zip`.

## Troubleshooting

| Message | Fix |
|---|---|
| `Dead Cells is not running` | Start the game first (the trainer looks for `deadcells.exe` / `deadcells_gl.exe`). |
| `no hero (start a run)` / `game paused or not in a run` | Enter a level and unpause; commands run on the game's update tick. |
| `spawning is disabled in Daily runs` | Working as intended: the trainer is for normal runs only. |
| `HashLink types not found (unsupported game version?)` | A game update changed something. Open an issue with `dctrainer.log`. |
| Anything else | Check `%TEMP%\dctrainer.log` (Windows) or the same path inside the Proton prefix (Linux). |

To unload the trainer, restart the game. Closing the trainer window only stops the UI.

## How it works

See [docs/HOW-IT-WORKS.md](docs/HOW-IT-WORKS.md). In short: Dead Cells runs on the HashLink VM. The injected DLL finds the game's HashLink types in memory and hooks the hero's per-frame update. On the game thread it then calls the game's own functions to create the item, apply its affixes and level, and spawn the drop.

## License

[MIT](LICENSE). Dead Cells and all game content belong to their respective owners.
