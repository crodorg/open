# open

**One command that opens anything, by rules you can read.** A file, a link, a magnet,
an address, `file.c:42` from a compiler error, or whatever is in the clipboard. Links
from web pages open in a sandbox.

![open -n shows what it would do for ten different things](open.png)

It is one C file and one rules file, in the spirit of the
[plumber](https://9fans.github.io/plan9port/man/man7/plumb.html) of Plan 9.

## Why not xdg-open

`xdg-open` looks up one program per file type in a database that every program you install
may write to. `open` runs down a text file of yours, and the first rule that fits wins:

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
`open -n THING` tells you what would happen, and `open -v` which line of the rules did it.

- **Exact arguments.** No rule hands text to a shell. A file named `$(rm -rf ~).pdf` is just a name.
- **Fast.** A file takes about 10 ms and a web page 3 ms on my laptop. `open` asks a server
  only when a link looks like a file: then a PDF opens in your PDF viewer, not in a browser tab.
- **It tells you when it fails.** If the program dies at the start, or within two minutes,
  you get a note with its error, not silence.
- **It knows where it is.** From a terminal the editor starts right there; from a menu or a
  browser it gets a new tmux window.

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
    xdg-mime default open.desktop x-scheme-handler/open x-scheme-handler/magnet application/pdf

`man open` has the whole rules language.

## Tests

    make test

About 300 checks: the rules, a local web server that misbehaves, private addresses in every
spelling, and a fake viewer that tries to break out of the sandbox. They need python3, tmux,
bwrap and `script` from util-linux. `test/viewers.sh` runs the real viewers on a hidden X server.

Used every day on Void Linux with X11. Not tried elsewhere.

## License

MIT/X. See `LICENSE`.
