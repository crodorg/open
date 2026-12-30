# open

**On a Mac you type `open` and the thing opens.** You do not think about which program.
It is one of the best commands Apple ships, and I wanted it on Linux.

Then I wanted more from it. This `open` also takes `main.c:42` from a compiler error, a
magnet link, a mail address, or nothing at all: then it opens what you just copied.

![open -n shows what it would do for ten different things](open.png)

## How I use it

**In the terminal**, for everything:

    open thesis.pdf
    open .                      # the file manager, here
    open main.c:42              # the editor, on line 42
    open lwn.net
    ls -t | head -1 | open      # the newest file in this directory

**From one key.** This is the one I would miss most. Alt+o runs `open` with no argument, and
it opens whatever is in the clipboard. Copy a link in a chat, a path from a log, an
address from a page: Alt+o. I do not look for the right window first.

**From everywhere else.** My file manager, my mail and my terminal do not each have a list
of programs. They all call `open`:

| Where | What I do | How |
|---|---|---|
| dwm | Alt+o: what I copied | `{ MODKEY, XK_o, spawn, SHCMD("open") },` |
| nnn | Enter on a file | `export NNN_OPENER=open NNN_OPTS=c` |
| aerc | a link or an attachment | `*/*=open {}` under `[openers]` in `aerc.conf` |
| tmux | click a link | see below |
| Firefox | a magnet or a mail address | `open.desktop`, see Install |

Not on dwm? Any window manager can bind a key to `open`. In i3 it is `bindsym $mod+o exec open`.

    # tmux.conf: a click on a hyperlink opens it, any other click is a normal click
    bind -n MouseDown1Pane {
        if -F '#{!=:#{mouse_hyperlink},}' {
            run-shell -b 'open #{q:mouse_hyperlink} >/dev/null 2>&1'
        } {
            select-pane -t =
            send-keys -M
        }
    }

That is the point of it. The day I change my PDF viewer, I change one line, and the
terminal, the key, the mail and the browser all follow.

## Next to Apple's

| | Apple's `open` | this one |
|---|---|---|
| `open file`, `open .`, `open URL` | yes | yes |
| `open` alone | prints the usage | opens the clipboard |
| `open main.c:42` | looks for a file of that name | the editor, on line 42 |
| a link to a PDF | the browser | your PDF viewer |
| who decides | the system, one app per type | a text file of yours |
| what would it do? | try it | `open -n THING` |
| `open -a App file` | yes | no: type `App file` |
| `open -R file`, show it in the Finder | yes | `open -g file` opens its folder |

## You decide, in a text file

Linux has `xdg-open`. It asks a database which program goes with a type, and every program
you install may write to that database. One day your images open in something you never chose.

`open` reads one file, from the top, and the first rule that fits wins:

```
# a PDF, a comic, a book
arg isfile $data
mime matches 'application/(pdf|postscript|epub\+zip)'
plumb start $PDF_VIEWER $file

# file.c:42 from a compiler: the file, at the line
data matches '(.+):([0-9]+)'
arg isfile $1
attr add addr=$2
plumb redo $file
```

A rule can look at the name, the content type, the host, the size, or what a server says.
So "YouTube goes to mpv, not to the browser" is a rule, and it comes with the file.
The idea is from the [plumber](https://9fans.github.io/plan9port/man/man7/plumb.html) of Plan 9.

When something opens in the wrong place, `open -n THING` says what it would do, and
`open -v` says which line of the rules did it.

## Small things that matter every day

It began as a shell script. At 870 lines I gave up and wrote it in C. What I learned on the way
is in there:

- **It tells you when it fails.** If the program dies at the start, or within two minutes,
  you get a note with its error. You do not sit there and wonder if you pressed the key.
- **It knows where it is.** From a terminal the editor starts right there. From a key or a
  browser there is no terminal, so it gets a new tmux window.
- **It is fast.** A file takes about 10 ms and a web page 3 ms on my laptop. It asks a server
  only when a link looks like a file.
- **A name is only a name.** No rule hands text to a shell. A file called `$(rm -rf ~).pdf`
  is a PDF with a stupid name.

## Links from web pages

Give `open` a link as `open:URL` and it treats it as hostile. A bookmark is enough to send
the page you are on, a PDF for example:

    javascript:location='open:'+encodeURIComponent(location)

- It goes to **public addresses only**. The address of every connection is checked, after
  every redirect, so a page cannot use it to reach your router or `localhost`.
- The downloaded file opens only in a small viewer, inside
  [bubblewrap](https://github.com/containers/bubblewrap): **no network, no home directory**,
  a clean environment. Anything else goes back to the browser.
- A `mailto:` link keeps the address, subject and body, and loses every other field.

These parts are in the C code, and no rule can turn them off. The limit is X11: a viewer that
is taken over can still see your other windows and keys. See `open(1)`.

## Install

You need libcurl to build, and `file` and `bwrap` to run.

    make
    make install                          # as root, to /usr/local
    mkdir -p ~/.config/open
    cp rules ~/.config/open/rules         # yours to edit
    cp contrib/tmux-open contrib/archive-list ~/.local/bin/

The programs are at the top of the rules: Firefox, zathura, nsxiv, mpv, nvim, nnn and
LibreOffice. Change them there, or set `BROWSER`, `PDF_VIEWER` and so on in your environment.
Magnets and torrents call `torrent add`: `contrib/torrent` does it with Transmission, and
[tw](https://github.com/crodorg/tw) shows them.

To let other programs use it:

    cp contrib/open.desktop ~/.local/share/applications/
    update-desktop-database ~/.local/share/applications
    xdg-mime default open.desktop x-scheme-handler/open x-scheme-handler/magnet \
        x-scheme-handler/mailto application/pdf

`man open` has the whole rules language.

## Tests

    make test

About 300 checks: the rules, a local web server that misbehaves, private addresses in every
spelling, and a fake viewer that tries to break out of the sandbox. They need python3, tmux,
bwrap and `script` from util-linux. `test/viewers.sh` runs the real viewers on a hidden X server.

Used every day on Void Linux with X11. Not tried elsewhere.

## License

MIT/X. See `LICENSE`.
