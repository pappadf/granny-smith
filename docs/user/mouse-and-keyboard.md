# Mouse and keyboard

The Mac gets your mouse and keyboard only when you hand them over. That
keeps your keys working in the emulator's own panels — the terminal, the
dialogs, the debugger — the rest of the time.

## 1. Capturing and releasing

1. **Click the Mac's screen** while the machine is running. The browser
   hides your pointer and the Mac's pointer follows your mouse. The click
   that captures is not passed on to the Mac. Only the main (left) button
   captures; a right-click opens the browser's menu as elsewhere on the page.
2. Use the mouse and keyboard as on a real Mac.
3. **Press Esc** to release them. The browser uses Esc for this, so to
   send Esc to the Mac use the terminal (§4). In the **Screen Mode** full
   screen the same Esc also leaves full screen ([The interface](interface.md) §6).

While the Mac has the keyboard, every key goes to the Mac, and a key the
Mac does not have does nothing: the browser does not act on it either.
So **F5** does not reload the page, and **Ctrl-D** does not bookmark it.
A few shortcuts the browser takes before the page sees them, such as
Ctrl-W (close the tab) and Ctrl-Tab (next tab), still work; before the
page closes it asks, so a running machine is not lost by accident.

The mouse is also released when you pause or shut down the machine, when a
dialog opens, and when you open a printed document. If the window loses
focus, any keys you were holding are let go, so no key stays stuck down.

While the mouse is *not* captured, typing goes to the emulator's panels,
not to the Mac.

## 2. Key map

Keys are mapped by their position, the same on every model.

| Your key | Mac key |
|---|---|
| Windows key (PC) / ⌘ Command (Mac) | ⌘ Command |
| Alt / ⌥ Option | ⌥ Option |
| Ctrl | Control |
| Shift | Shift |
| Backspace | Delete |
| Enter / Return | Return |
| Esc | releases the mouse (send Esc to the Mac from the terminal, §4) |
| Arrow keys | Arrow keys |
| Page Up, Page Down, Home, End, Delete (forward) | the same keys of the Apple Extended Keyboard |
| Insert | Help |
| Num Lock | keypad Clear |
| F1 – F12 | F1 – F12 (on extended keyboards) |
| Numeric keypad | Numeric keypad |
| ` and the extra key left of Z on international keyboards | the corresponding Mac keys |

On a PC, **Command is the Windows key**, not Ctrl. Some browser and system
shortcuts (for example Windows-key combinations handled by the operating
system) never reach the page; keys the Mac does not have are swallowed,
not passed to the browser (§1).

### 2.1 Macintosh Plus

The Plus has the Macintosh Plus keyboard: the main keys, arrow keys and a
numeric keypad, but no Control, function keys, Help, Page Up, Page
Down, Home, End, forward Delete or the international key left of Z. Those
keys do nothing on the Plus; the Mac never sees them.

### 2.2 Lisa and Macintosh XL

The Lisa keyboard has no Control key. Ctrl is sent as the Apple
(Command) key instead, so Ctrl-D works as Apple-D — for example to end
input in Xenix.

Alt is the Lisa's Option key, and backquote (`` ` ``) its `` ` ``/`~` key.
Backslash (`\`, and `|` with Shift) types on the Lisa's `\`/`|` key.
The Lisa has no function keys, or keypad `*`, `+`, `/` and `=`. These keys
do nothing while the Lisa has the keyboard; the browser does not act on them
either (**F5** does not reload the page).

## 3. Caps Lock

The Mac's Caps Lock follows your keyboard's Caps Lock light, and it stays
set across restarts, as the locking key on a real Mac keyboard does. The
**⇪ Caps Lock** chip in the status bar shows its state; click it to latch
Caps Lock on a keyboard that has none. The latch stays while you type, until
you click the chip again or switch your keyboard's own Caps Lock. (Holding Caps Lock down at startup
matters on some systems — for example to start Mac OS 8 (Copland) from a
volume that has it installed.)

## 4. Typing from the terminal

The terminal can press keys and move the mouse on the Mac without
capturing anything — handy for keys the browser keeps for itself, or for
repeatable steps:

```
machine.input.keyboard.type "Hello"          type a short line (newline = Return)
machine.input.keyboard.press "esc"           tap one key (by name or key code)
machine.input.keyboard.down "command"        hold a key …
machine.input.keyboard.press "q"             … press another …
machine.input.keyboard.up "command"          … and let go: Command-Q
machine.input.mouse.move 100 40 "global"     move the pointer to screen position 100, 40
machine.input.mouse.click true               press the button (false releases it)
```

These work on every model, the Plus and the Lisa included, with one exception:
a Lisa or Macintosh XL has no `"global"` positions. There
`machine.input.mouse.move 10 5` moves the pointer by that much from where it
is. Under Mac OS 9 on the Power Macintosh G3 the `"global"` form does not
move the pointer either; the relative one does. `machine.input` is
the one path to the keyboard and the mouse whatever carries them. The System
panel shows that node as **ADB** only on a machine that has an Apple Desktop
Bus; on a Lisa it reads **COPS** (the microcontroller its keyboard and mouse
go through), and on a Plus or earlier **Keyboard & Mouse**. See
[The terminal](terminal.md).

## 5. Copy and paste

Text cannot yet be pasted from your computer into the Mac. To move text or
files between the two, use a shared folder or a disk image — see
[Sharing files with the Mac](sharing-files.md). In the terminal panel, the
usual copy and paste shortcuts work.
