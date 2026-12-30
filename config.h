/* open: the fixed sandbox for files fetched for open: links (src=web).
 * No rule can change these; see open(1), SANDBOX. */

/* read-only binds a sandboxed viewer gets (~ = $HOME); a missing one is
 * skipped. A symlink binds its target, so name a linked file itself: a bound
 * dir's links to places outside it would dangle. */
static const char *sandbox_binds[] = {
	"~/.config/zathura", "~/.config/nsxiv", "~/.config/mpv",
	"~/.config/fontconfig", "~/.local/share/fonts", "~/.cache/fontconfig",
	"~/.config/gtk-3.0/settings.ini", "~/.config/gtk-3.0/gtk.css",   /* zathura */
};

/* files no sandboxed viewer may load: /dev/null is mounted over each */
static const char *sandbox_hide[] = {
	"/usr/lib/zathura/libps.so",   /* ghostscript, whatever zathura sniffs */
};

/* arguments a sandboxed viewer gets after argv[0] (by its basename): with no
 * /dev/dri and its own IPC namespace, mpv draws with plain Xlib; nvim runs
 * bare (no config or plugin is bound) and a web file's modeline sets nothing */
static const char *sandbox_args[][2] = {
	{ "mpv", "--vo=x11" },
	{ "mpv", "--hwdec=no" },
	{ "nvim", "--clean" },
	{ "nvim", "--cmd" },
	{ "nvim", "set nomodeline" },
};

/* viewers that get the sound sockets (argv[0] basename) */
static const char *sandbox_sound[] = { "mpv" };

/* TERM for a sandboxed terminal app in a tmux window: tmux's default-terminal */
#define TMUX_TERM "tmux-256color"

/* 1 = TIOCSTI on: a sandboxed terminal app could type into its terminal */
#define TIOCSTI_PATH "/proc/sys/dev/tty/legacy_tiocsti"
