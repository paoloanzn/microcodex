# Contributing

Thank you for your interest in contributing to MicroCodex.

## Reporting issues

Before opening an issue, please search the existing issues to avoid duplicates. When reporting a bug, include:

- A clear description of the problem
- Steps to reproduce it
- The expected and actual behavior
- Your operating system and compiler version
- Any relevant logs or error messages

Never include credentials, access tokens, or other sensitive information.

## Development setup

MicroCodex requires a C++23 compiler and `make`. Its C dependencies (termbox2, md4c and BearSSL) are git submodules under `vendor/`.

```sh
git clone --recurse-submodules https://github.com/paoloanzn/microcodex.git
cd microcodex
make
```

The executable is written to `build/microcodex`.

## Making changes

1. Fork the repository and create a branch from the default branch.
2. Keep changes focused and avoid unrelated refactoring.
3. Follow the style of the surrounding code.
4. Add or update tests when behavior changes.
5. Run the same checks as CI:

   ```sh
   make WERROR=1           # build with warnings as errors
   make test               # run the test suite
   make lib WERROR=1       # build libmicrocodex, which must not need anything from app/
   make format             # apply .clang-format (CI checks with clang-format 18)
   make lint               # run .clang-tidy with warnings as errors (clang-tidy 19 or newer)
   make test-static        # build the Linux release executable with zig 0.14.1 and test it
   make fuzz               # optional: a minute of random sessions (runs nightly, not in CI)
   make footprint FOOTPRINT_BASE=origin/main  # size and memory budgets of the release executable, and growth over main
   shellcheck install.sh launcher.sh tests/*.sh
   ```

   Run `make clean` before `make WERROR=1` so every source is compiled again. Different clang-format versions can format the same code differently, so if `make format` disagrees with CI, use version 18: `make format CLANG_FORMAT=clang-format-18`. `make lint` also writes `build/compile_commands.json`, which clangd reads (see `.clangd`).

   To make `git blame` skip bulk formatting commits, run `git config blame.ignoreRevsFile .git-blame-ignore-revs` once.

## Pull requests

When opening a pull request:

- Use a clear, descriptive title.
- Explain what changed and why.
- Link any related issues.
- Describe how the change was tested.
- Keep each pull request limited to one logical change.
- Ensure the project builds without warnings, passes `make lint` and `make format-check`, and all tests pass.

> [!NOTE]
> Please do not submit AI-generated pull request descriptions or diffs without reviewing them carefully. Contributors are responsible for understanding and validating everything they submit.

By submitting a contribution, you agree that it will be licensed under the repository's [Apache License 2.0](LICENSE).
