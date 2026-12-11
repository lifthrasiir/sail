# sail: scrolling tail

**sail**(1) is like `tail`, but displays a live preview on certain circumstances. Otherwise it should behave same. It's useful for reviewing the output of long-running tasks without buffering everything, and also useful for coding agents (because they use `tail` for the very same reason).

The live preview is only enabled when:

* `stdin` is not a tty.
* `stdout` and `stderr` is the *same* tty.
* `-P` option is not given.
* [`NO_COLOR`](https://no-color.org/) or `SAIL_NO_PREVIEW` environment variables are not set or set to the empty string.

sail is a Public Domain ([equivalent](./LICENSE.txt)) software. This software was almost entirely written by Claude Opus 5.5.

