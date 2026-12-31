# tinyvidx

![tinyvidx](tinyvidx.png)

A small X11 video player around [tinyvid](https://github.com/realgraybox/tinyvid):
the picture, a playlist beside it and controls below, in one window. One C
file, Xlib only: no toolkit, no Python, no fonts needed on the machine.

    tinyvidx [-c rcfile] [-d] [-e] [-f] [-n] [file | folder | playlist.m3u ...]

    -e   add the files without playing them
    -f   start in fullscreen
    -n   a new tinyvidx, even if one is running
    -d   print the settings as an rc file

It needs tinyvid 1.2.0 or newer recommended (its `-w`, `-c` and `-t`), beside tinyvidx or
in PATH; or set `engine` in the rc file.

- The window starts at a fixed size, whatever the video's; the picture is
  fitted into it with its aspect ratio kept. The default, 860x442, gives a
  640x360 picture. Resize it freely.
- Fullscreen (`f`, double-click) shows the picture only, with tinyvid's own
  keys, clicks, messages and help.
- Drop files or folders on the picture to play them at once, or into the
  playlist at the place you want them.
- Time bar with the time under the pointer; click or drag to jump.
- Goes on where a video was left (Back starts it over). Remembers playlist and
  volume. Shuffle, repeat all / one, .m3u playlists.
- Files that can't be played are skipped, with tinyvid's reason in the bar.
- One tinyvidx per display: files opened later go to it.

## Build

    make                      # 6x13 font
    make ALL_FONTS=1          # also 7x14, 9x15, 10x20
    make STATIC=1             # static; i386 toolchains link statically anyway
    make SMALL=0              # without the size flags (position-independent)
    make install PREFIX=/usr  # program, menu entry, icons, man page
    make dist VERSION=0.1.1 PLATFORM=...

82 KB dynamic (x86-64 glibc, gcc 13, stripped). For a small static libX11 see
tinyplayx's README.

## Keys

    Space, p              play / pause            .      next picture
    Left Right            10 s back / on          + - m  volume, mute
    f, double-click       fullscreen              Esc    leave it
    n b t                 next / back / stop      u r    shuffle, repeat
    s  z x                subtitles; earlier / later
    a d o h               tinyvid's aspect, deinterlacing, time, help
    l                     playlist on / off
    Up Down Enter         select and play (playlist shown)
    Shift+Up, Shift+Down  move the selected video;  j: the one playing
    Delete, Shift+Delete  remove it / clear the playlist
    Ctrl+O D L S          add videos / a folder / a playlist; save it
    ?, F1   q             key help; quit

A click on the picture pauses (`click = jump` in the rc file: jumps, as in
fullscreen); the wheel moves 10 s there and changes the volume over the
controls. In fullscreen, or with the playlist hidden, Up, Down, PgUp, PgDn and
Home jump in the video as tinyvid's do.

## Settings

    mkdir -p ~/.config/tinyvidx
    tinyvidx -d > ~/.config/tinyvidx/tinyvidxrc

Colours have tinyplayx's names, so its themes work here. The session is
`~/.config/tinyvidx/state.m3u`, an ordinary playlist.

## How it drives tinyvid

One process a video: `tinyvid -t -c -w WINDOW -v VOLUME [-m] [-s SECONDS] FILE`.
Commands go to its stdin, its reports are read from stderr. An InputOnly
window lies over the picture, so mouse and keys always reach tinyvidx, which
passes tinyvid's on as `key K` and `seek T`. If tinyvid crashes, tinyvidx goes
on with the next video; if tinyvidx is killed, tinyvid ends with it.

## Bundled code

`xfileselect/` is the file dialog, copied unmodified from
[xfileselect](https://github.com/realgraybox/xfileselect) (commit ce9d59b).
To update it:

    cp ../xfileselect/xfileselect.[ch] ../xfileselect/README.md xfileselect/

It draws with tinyvidx's `xbmfont/`, so its own copy of that is not needed.
Colours and window size are set where tinyvidx.c includes it. `path_is_dir()`
and `add_dir()` there also use its `fc_stat()` and `fc_dir_*()`, which are not
in its header: look at these two if an update does not compile.

## Licence

zlib - see LICENSE. Playlist, dialog and drop code is tinyplayx's;
xfileselect/ and xbmfont/ keep their own licences (zlib; the fonts are
public domain).
