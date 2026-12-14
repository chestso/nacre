# nacre

**Homepage:** <https://chest.so/nacre/>

A C library for building terminal user interfaces with the
[Elm Architecture](https://guide.elm-lang.org/architecture/)
(Model-View-Update), translated into idiomatic C. nacre ships the whole stack
in one package: a runtime, a style/layout system, and a component collection.

Two documents cover usage:

- **[docs/USING-NACRE.md](docs/USING-NACRE.md)** is the guide. Build an app
  from nothing, see how a turn and a paint work, and find out where the design
  bends. It walks through [`docs/pulse.c`](docs/pulse.c), a complete app.
  Compile and run it.
- **[docs/API.md](docs/API.md)** is the reference. Every public entry point,
  ownership rules, and a small example per subsystem.

## Why "nacre"?

Nacre is mother-of-pearl: the iridescent lining a shell builds up one thin
layer at a time. Pearls are made of it. The name fits a library that composes
a display layer by layer. It also joins the chest-and-treasure family (chest,
coffer, mudlark). The project was formerly called **boba**, after the tapioca
pearls in bubble tea. The pearl moved from the teacup to the treasure chest.

## What nacre provides

Three parts:

**Runtime** (`TuiRuntime`) owns the event loop, raw mode and signals. It
parses input into messages and calls your `update()`. It runs the commands
that come back, calls `view()`, and paints each frame in one write. Two render
modes: alt-screen (full-screen) and inline (primary buffer, cursor-up repaint).
Runs on Unix (poll, termios, signals) and Windows (ConPTY or a real console);
see [ARCHITECTURE.md](ARCHITECTURE.md) § Runtime modes.

**Style** (`TuiStyle`) is a value-typed record. It covers colors (ANSI / 256 /
truecolor / adaptive), attributes, padding/margin, alignment, and borders.
Setters take and return a value, so styles compose without mutation.

**Components** are reusable widgets:

- `textinput`: editing, history, completion, Unicode, multi-line, wrap/clip
- `viewport`: scrollable output area with copy-mode selection
- `list_popup`, `statusline`: completion popup and a one-row chrome composer
- `stream` (`TuiTranscript`): streaming transcript, committed in one atomic
  write

Details and examples: [docs/API.md](docs/API.md) §8–11.

## Getting started

```sh
./autogen.sh && ./configure --prefix="$HOME/.local" && make && make install
cc -o pulse docs/pulse.c $(pkg-config --cflags --libs nacre)
./pulse
```

That installs a development build: ASan and UBSan on Unix. The installed
`nacre.pc` records the sanitizer flags, so the link resolves. For shipping,
configure with `--enable-release`. Details in [CONTRIBUTING.md](CONTRIBUTING.md)
§ Configure flags.

An app is one `TuiComponent`:

```c
typedef struct TuiComponent {
  TuiInitResult (*init)(void *config);                        /* model + optional command */
  TuiUpdateResult (*update)(TuiModel *model, TuiMsg msg);     /* handle a message */
  TuiView (*view)(const TuiModel *model, DynamicBuffer *out); /* content + declared modes */
  void (*free)(TuiModel *model);                              /* cleanup */
} TuiComponent;
```

`view()` writes content rows and returns a `TuiView`. It declares the frame's
terminal state: render mode, mouse, keyboard flags, bracketed paste, cursor,
window title. The runtime compares the declarations with the terminal's state
and sends only the changes. A complete counter app is in
[docs/API.md](docs/API.md) §1.2.

### Where to read what

| Topic                                                        | Read                                                      |
| ------------------------------------------------------------ | --------------------------------------------------------- |
| Your first app, step by step                                 | [docs/USING-NACRE.md](docs/USING-NACRE.md) §1–2           |
| A turn, a paint, and why one paint is one write              | [docs/USING-NACRE.md](docs/USING-NACRE.md) §3             |
| `send` vs `post`, custom messages and commands               | [docs/USING-NACRE.md](docs/USING-NACRE.md) §1.3–1.4, §3.4 |
| Where the design departs from Elm                            | [docs/USING-NACRE.md](docs/USING-NACRE.md) §4             |
| Any public function, with examples                           | [docs/API.md](docs/API.md)                                |
| Internals: core types, components, the frame, the parser     | [ARCHITECTURE.md](ARCHITECTURE.md)                        |
| Building, configure flags, Windows/MSYS2, tests, conventions | [CONTRIBUTING.md](CONTRIBUTING.md)                        |

## Building and testing

Pure GNU Autotools:

```sh
./autogen.sh
./configure --prefix=$HOME/.local
make -j"$(nproc)"
make check          # unit tests + tmux end-to-end tests
make install
```

`make check` runs hermetic unit tests under `tests/`. It also runs terminal
end-to-end tests that drive a mini-app inside a real `tmux` session. The tmux
scripts register themselves when `tmux` is found at configure time. `make
format` runs clang-format, shfmt and dprint. Adding tests:
[CONTRIBUTING.md](CONTRIBUTING.md).

## Maintainer

Thomas Christensen

This project is licensed under the [MIT License](COPYING).
