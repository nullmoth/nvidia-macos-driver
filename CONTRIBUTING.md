# Contributing

Bug reports and pull requests are welcome. Please read this first; it keeps the queue small enough that every PR
gets a real review.

## Reporting a bug

1. Press Send logs in the 1401 app (Windows or Mac). It gives you a report ID like `NM-ABCD1234`.
2. Open an issue with the bug form and put the report ID in it.
3. Describe what you see in a few sentences of your own. The logs are in the report, so don't paste them in.

One problem per issue. If you found the cause, say how you know: what you ran and what it printed.

## AI tools are welcome, unchecked output is not

We use AI tools on this project and you can too. What matters is that a human maintainer can review, understand and
keep what you send. So:

- You are responsible for every line, whoever or whatever typed it. Read it, understand it, and be ready to answer
  review questions about it yourself.
- Check it before you send it: build it, run it on real hardware, and say what you ran and what it printed. Kernel
  and driver changes must have booted on a real machine.
- Say in the PR if an AI tool wrote a large part of the change. It is not a mark against you; it tells the reviewer
  where to look harder.
- No pasted chat output: no long generated descriptions, no invented results, no "say the word and I will add it".
  A short description in your own words is worth more than a long generated one.
- Keep it small and plain. Code a human can follow beats clever code nobody can maintain.

Contributions that are clearly unchecked (code that does not build, tests that were never run, descriptions that do
not match the change, made-up logs or measurements) are closed without review.

## Pull requests

- Understand it. You have to be able to explain every line and answer review questions about it.
- One change per PR. A fix, a feature or a cleanup, not all three. Small PRs get merged; 2,000-line PRs sit.
- Say what you tested. Your card, macOS version, and what you did to check it. "Builds" is not tested.
- Keep the description short: what was wrong, what you changed, how you tested it. Link the issue.
- Commit messages: `component: short summary` under 72 characters (`NVRMFB: fix 165 Hz mode missing`), then a
  plain explanation if one is needed.
- Comments in code explain why the code does what it does. They are not a log of when you found something.
- Sign off every commit (`git commit -s`). It certifies you wrote the change or may submit it under this
  repository's licence (Developer Certificate of Origin, <https://developercertificate.org>).
- The licence is GPL-3.0-only (`LICENSE`); what you contribute is released under it.

Kernel changes (`kexts/`) need a boot on real hardware before they can be merged, because a bad kext stops the
machine from starting. Say which card you booted it on.

## How your pull request lands

- You get a reply within seven days: merged, changes asked for, or a plain reason it cannot go in.
- A change we take is merged as you wrote it, or picked onto `main` with you still the author. When a fix has to be
  folded into a release commit, you are named as co-author on it and listed in [CONTRIBUTORS.md](CONTRIBUTORS.md).
- If your fork is older than 25 November 2026, its history no longer matches ours and the pull request shows
  hundreds of files. Open it anyway: we move your commits onto the current `main` for you and keep you as author.

## Where help is needed

See the issues labelled `help wanted`. The areas with the most open problems:

- Turing (GTX 16, RTX 20): flicker and black screens on cards with a small BAR.
- Display: ultrawide and high refresh rate modes, hot-plugging a monitor.
- Video: hardware decode in sandboxed processes (Chrome, Photos).
- Laptops: machines where the screen is wired to the Intel GPU.

If you own a card we haven't tested, a working report (the "It works" form) is as useful as code.

## Building

See [docs/HOW-IT-WORKS.md](docs/HOW-IT-WORKS.md) for the layout of the source and how each part is built.
Setting up, the tests and the rules for changes are in [DEVELOPING.md](DEVELOPING.md).
