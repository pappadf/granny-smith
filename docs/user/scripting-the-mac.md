# Scripting the Mac

From [the Terminal](terminal.md) you can ask applications running on the
emulated Mac for things, and have them do things: open a document, list a
folder, rename a disk, shut the Mac down. It uses System 7's **program
linking**, as another Macintosh on the network would.

What you need:

- **System 7.5** on the Mac, with the Finder running. These pages are written
  for it; on System 7.1 the Finder has not been seen to answer, and other
  versions are untested.
- **AppleTalk** set to **Active** for the machine ([New Machine](new-machine.md)).
- Program linking switched on, once (§1).

## 1. Turning program linking on

On the Mac:

1. From the Apple menu, open **Control Panels**, then **Sharing Setup**.
2. Type an **Owner Name** and a **Macintosh Name**; the Mac refuses to start
   without them.
3. Under **Program Linking**, click **Start**. Wait for the button to read
   **Stop**, and close the window.
4. Open **Control Panels**, then **Users & Groups**, and double-click
   **&lt;Guest&gt;**.
5. Under **Program Linking**, turn on **Allow guests to link to programs on this
   Macintosh**. Close the window; if the Mac asks, save the change.

The setting stays on the Mac's disk.

To check, in the Terminal:

```
gs.aevt.browse()
```

It lists the applications that can be asked; the **Finder** is one of them.

## 2. Asking the Finder

```
finder = gs.aevt.app("Finder")
finder.startup_disk.name:get()
finder.startup_disk.free_space:get()
finder.startup_disk.items.every.name:get()
finder.startup_disk.folders["System Folder"].items.count
```

Write what you mean from the outside in, separated by dots, and end with what
to do with it:

| Ending | Does |
|---|---|
| `:get()` | Answers its value |
| `:set(value)` | Changes it |
| `:open()` | Opens it, as a double-click does |
| `.count` | Answers how many there are |

Things come in groups. Pick from one by name (`items["SimpleText"]`), by number
(`windows[1]` is the front window, `items[-1]` the last item), or take them all
with `.every`.

| Groups | `disks`, `folders`, `files`, `items` (files and folders), `applications`, `documents`, `aliases`, `containers`, `windows`, `processes` (the running applications) |
|---|---|
| **Of the Finder** | `startup_disk`, `system_folder`, `desktop`, `trash`, `selection`, `version`, `frontmost`, `file_sharing` |
| **Of an item** | `name`, `kind`, `size`, `physical_size`, `comment`, `label`, `position`, `creator`, `version` |
| **Of a disk** | also `capacity`, `free_space` |
| **Of a window** | `name`, `bounds`, `position`, `index`, `view`, `visible` |

Sizes are in bytes.

## 3. Having it do things

```
disk = finder.startup_disk
disk.items["SimpleText"]:open()                       -- start an application
disk.folders["System Folder"]:open()                  -- open a folder
disk.name:set("Work")                                 -- rename the disk
disk.items["SimpleText"].comment:set("for letters")   -- fill in Get Info
finder.windows[1].position:set{x = 60, y = 70}        -- move the front window
gs.aevt.restart()                                     -- Special › Restart
gs.aevt.shutdown()                                    -- Special › Shut Down
```

The Mac keeps running while the Terminal waits for an answer. If the Mac is
paused, it runs for as long as the answer takes and is paused again.
**Ctrl-C** stops waiting.

## 4. In a script

These work the same in a Lua script:

```lua
local disk = gs.aevt.app("Finder").startup_disk
for _, name in ipairs(disk.items.every.name:get()) do
  print(name, disk.items[name].kind:get())
end
```

`gs.try(function() return disk.items["Maybe"].name:get() end, "none")` answers
`"none"` instead of stopping the script when there is no such item.

## 5. When it does not work

| Message | What to do |
|---|---|
| `no Mac on the network accepts program links` | Program linking is off, the Mac is still starting up, or AppleTalk is inactive. Do §1 |
| `… was not found on the network: is it running …` | The application is not running (open it with the Finder first), or cannot be linked to. SimpleText, for one, can be opened but not asked |
| `requires an authenticated link` | `<Guest>` may not link. Do §1, steps 4 and 5 |
| `no such object (error -1728)` | There is nothing of that name or number. Check the spelling with `.every.name:get()`, which gives this error too when there are none |
| `the application does not handle this event (error -1708)` | The application understands only *open* and *quit* (`gs.aevt.quit("Find File")`) |
| `several machines have a port named 'Finder'` | Say which: `gs.aevt.app("Finder", "My Mac")`, by its Macintosh Name |
| `no reply within the instruction budget` | The application is busy, or shows a dialog that waits for you |
