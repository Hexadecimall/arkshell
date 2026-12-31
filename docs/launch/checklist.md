# Launch-day checklist

Goal: a clean, honest launch for **v0.8.0** that earns real stars — the notability that later unlocks `brew install arkshell` from Homebrew **core** (no tap).

## Before you post (do these first — a broken first impression is fatal)

- [ ] `main` builds green in CI on macOS, Linux, **and** Windows (badge is green in the README)
- [ ] Tag `v0.8.0` pushed; the Release workflow attached prebuilt binaries + SDKs for macOS, Linux (`x86_64` + `aarch64`), and Windows (`x86_64`)
- [ ] `brew install hexadecimall/arkshell/arkshell` works from a clean machine
- [ ] `curl -fsSL https://raw.githubusercontent.com/Hexadecimall/arkshell/main/install.sh | sh` works on a fresh macOS **and** a fresh Linux box
- [ ] `ark.exe` runs cleanly in Windows Terminal on Windows 11
- [ ] Record `demo/ark.gif` with `vhs demo/ark.tape` and uncomment the hero `<img>` in `README.md`
- [ ] **Set the GitHub repo description + topics** (see `pitch.md` → they drive search/discovery)
- [ ] Pin the repo on your GitHub profile

## Post (space these out over a day or two, not all at once)

- [ ] **Show HN** — best Tue–Thu, ~9–11am ET. Title + body in `show-hn.md`. Reply to every comment for the first few hours; that's what keeps it on the front page.
- [ ] **r/commandline** (and maybe r/unix / r/cpp) — body in `reddit-commandline.md`. Reddit hates ads; lead with the interesting *technical* thing (from-scratch C++20, native 4-shell syntax, `assh`, C++/Rust plugins).
- [ ] **Lobsters** (needs an invite) — `lobsters.md`. Tag `unix`, `c++`, `release`.
- [ ] Post the GIF on X/Mastodon/Bluesky with a one-liner from `pitch.md`.
- [ ] Drop it in relevant Discords/Matrix (r/commandline-adjacent, terminal nerds, Windows Terminal / Rust / C++ groups).

## The rules that make or break it

1. **Never buy/beg for stars or fake engagement.** HN/Reddit sniff it out and it backfires. Let the work speak.
2. **Be present.** The single biggest lever is replying thoughtfully to every comment in the first 2–3 hours.
3. **Be honest about status.** Explaining real strengths *and* edge-case boundaries earns far more trust than hype.
4. **Lead with the hook, not a laundry list.** People click for *"from-scratch C++20 shell with native Bash/Zsh/Fish/PowerShell syntax, C++/Rust plugins, and `assh` over SSH with zero remote install"*.

## After the spike

- [ ] Triage issues/PRs fast while attention is high; a responsive maintainer converts drive-by visitors into contributors.
- [ ] When you cross Homebrew-core's notability bar (roughly: ~75+ stars, 30+ forks/watchers, a stable tagged release, active maintenance), open a PR to `Homebrew/homebrew-core` with the formula. See `homebrew-core.md`.
