# How it works

```
 browser ──HTTP──▶ DeadCellsTrainer.exe ──named pipe──▶ dctrainer.dll (inside deadcells.exe)
  (UI)             (Go: injector, catalog, API)          (C: hook + HashLink calls on the game thread)
```

## 1. The game

Dead Cells is written in Haxe and runs on the **HashLink** VM. The Steam Windows build is a 32-bit process. Its bytecode is embedded in `deadcells.exe` and JIT-compiled at startup, and `libhl.dll` exports the runtime API (`hl_dyn_getp`, `hl_dyn_call_safe`, `hl_alloc_obj`, …).

The trainer does **not** patch any file. Everything happens in memory while the game runs.

## 2. Injection (`app/main.go`)

- Finds `deadcells.exe` (or `deadcells_gl.exe`) with a process snapshot.
- Writes the embedded DLL to `%TEMP%\dctrainer-<crc>.dll`.
- Loads it with `CreateRemoteThread(LoadLibraryW)`. The injector is built as 32-bit, so the address of `LoadLibraryW` is valid in the 32-bit game process.

## 3. Finding the game's types (`dll/dctrainer.c`)

HashLink keeps one `hl_type` per class, and each class name is a UTF-16 string. To find the classes it needs without relying on hard-coded addresses, the DLL scans memory in three passes:

1. It looks for the UTF-16 names, such as `en.Hero`, `pr.Game`, `tool.InventItem`, `en.inter.ItemDrop`, `level.ItemGen` and `String`.
2. It looks for pointers to those names: `hl_type_obj.name`, at offset 12 on x86.
3. It looks for pointers to each `hl_type_obj` that are preceded by kind `HOBJ` (11). That pointer is the `hl_type`.

Each class's static object is reached through `hl_type_obj.global_value`. Fields and methods are then accessed by name hash with `hl_dyn_getp`, so offsets don't matter.

## 4. Running on the game thread

Game logic isn't thread-safe, so commands must run inside the game loop. The DLL looks up the `pindex` of `fixedUpdate` in `en.Hero`'s proto table. It then swaps that slot in the **live hero's** vtable (`hl_type.vobj_proto`) for a small C function. The live hero is a subclass, `en.hero.Beheaded`, which is why the DLL uses its vtable and not the one for `en.Hero`.

The C function runs any pending command, then calls the original `fixedUpdate`.

The named-pipe thread puts one command into a single-slot queue and waits up to 5 s. If the game is paused or the player isn't in a run, `fixedUpdate` doesn't tick and the command times out.

## 5. Spawning an item

All of this goes through `hl_dyn_call_safe`, which catches game exceptions and reports them:

1. `InventItem.fromItem(id, level)` creates the item at that level. Damage scaling is the game's own.
2. Affixes:
   - **Random**: build a fresh `ItemGen(seed)` and call `generateStats(item, user)`. This is the same roll as normal loot.
   - **Pick**: `clearAffixes()`, then `addAffix(id)` for each affix that passes `canReceiveAffix(id)`.
   - **Legendary**: add the `Legendary` affix plus the item's legendary affixes, then `ItemGen.finalizeLegendary`.
3. `new ItemDrop(level, heroCx, heroCy, item)` followed by `init()` puts the drop on the floor under the hero.

Two HashLink details matter here:

- A `__constructor__` read from a class object is a closure bound to that class object. The DLL rebinds it to the freshly allocated instance before calling it.
- Arguments of type `ref<T>` can't be passed through `hl_dyn_call`, so the DLL passes `null`, which means the default value.

**Daily runs**: the game creates `Game.scoring` (a `ScoringMode`) only when the run starts on a Daily level (level group 4, the `S_*` levels). `SPAWN` checks that field and refuses to run in a Daily.

"Hide locked items" calls `user.itemMeta.hasUnlockedItem(id)` for each item.

## 6. Catalog and icons (`app/catalog.go`)

The UI reads three files straight from the user's own `res.pak` at runtime. Nothing from the game is bundled with the trainer.

- `data.cdb`: the CastleDB JSON with the item and affix sheets.
- `lang/main.<lang>.mo`: the gettext translation for the chosen language.
- `cardIcons.png`: the icon atlas, made of 24 px tiles. Each item's `icon.x` and `icon.y` give its tile.

`res.pak` format: the magic bytes `PAK`, a version byte, the header size, the data size and a 64-byte stamp. After that comes a recursive tree of entries, each with a name and flags; directories list their children, and files store a position, size and checksum. File data starts at the header size, after a `DATA` marker.

## Pipe protocol

`\\.\pipe\dctrainer-v2` takes one command per line. Replies start with `OK` or `ERR`.

| Command | Reply |
|---|---|
| `PING` | trainer version |
| `STATUS` | init state (`ready`, `scanning memory for types`, error) |
| `UNLOCKED id1,id2,…` | unlocked ids |
| `AFFIXES itemId a1,a2,…` | affixes the item accepts |
| `SPAWN id level legendary(0/1) mode(r/m) affixes(-/a,b) count` | `spawned=N skipped=…` |
