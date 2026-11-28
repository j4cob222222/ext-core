# ext-core

The game-compatibility backend that the Kiwi Native launcher can download as an optional add-on. It is an Eden-derived emulator core (GPL-3.0-or-later) built as a shared library that the launcher loads in a process of its own. Each release ships this source tree for that exact build, a `manifest.json` with the library's sha256, and the release index the launcher reads.

Licensed under the GNU General Public License v3.0 or later: see `LICENSE`. Individual files keep their own SPDX headers and copyright notices, and `.reuse/dep5` lists third-party files and their licenses.
