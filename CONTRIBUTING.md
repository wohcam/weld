# Contributing to weld

Thank you for spending your time on weld. Questions and ideas go to
[Discussions](https://github.com/wohcam/weld/discussions), bugs and concrete requests to
[issues](https://github.com/wohcam/weld/issues/new/choose), and vulnerabilities only through
[`SECURITY.md`](SECURITY.md).

## Get set up

The quickest start is the dev container: open the repository in VS Code with the Dev Containers extension or in GitHub
Codespaces, and every Linux preset works. Otherwise install the tools of [`BUILDING.md`](BUILDING.md). Then:

```sh
cmake --workflow --preset gcc-debug     # configure, build and test; msvc-debug on Windows
```

Before you commit, run `scripts/check.sh` (Linux or the dev container) or `scripts/check.ps1` (Windows): they build and
test the presets that catch most problems, clang-tidy included. A CI job for a preset prints, when it fails, the
command that reproduces it.

## What a change needs

- **A test.** A bug fix comes with a test that fails without it; a new behaviour with tests of it. The unit tests are
  in `tests/unit/`, the command-line tests in `tests/tool/run.cmake`.
- **Clean builds.** Warnings are errors in every preset, clang-tidy runs in the `clangcl-*` and `clang-debug` presets,
  and `clang-format` (the repository's `.clang-format`) decides the layout of C and C++ code.
- **Few comments.** Write one only for a constraint, a trade-off or a trap that the code cannot show; never restate the
  code.
- **ASCII punctuation** in code, comments, docs and commit messages.
- **One-sentence commits**: a subject line that says what the change does, no body. Every commit builds and passes its
  tests on its own.
- **The contracts.** Patch format version 1 (`FORMAT.md`) is frozen: a change that would make a valid version 1 patch
  apply differently, or be refused, cannot land in 1.x. The public API follows
  [Compatibility](docs/explanation/compatibility.md): add, do not change or remove. Ask in an issue first before
  starting on either.
- **Docs.** A change that users see updates the page that describes it under `docs/`, and `CHANGELOG.md`.

## Pull requests

Keep a pull request to one topic and its diff as small as the change allows. Every pull request runs the whole of
`ci.yml` on GitHub-hosted runners: every preset but `tidy` on Windows and Linux, the bindings, the dev container and the
other platforms. The workflows of a pull request from outside the project run only after the maintainer approves them.

## Using AI tools

Pull requests written with the help of AI tools are welcome under the same rules as any other, and these:

- **Understand and defend every line** as if you wrote it yourself; the review will ask you to.
- **Build and test it yourself first**, with `scripts/check`, and say what you ran.
- **Keep the diff minimal.** No drive-by refactoring, renaming or reformatting.
- **Watch for confident, wrong code**, especially around the patch format, memory limits and error codes.
- **Say that an AI tool was used**, and for what, in the pull request.
- **Ask before redesigning.** A model reads the code but not the reasons behind it; if a design looks wrong, open an
  issue and ask why it is that way before replacing it.

Pull requests that break these rules are closed.

## Where things are

| Path | Contents |
|---|---|
| `include/weld/` | Public headers; `weld.hpp` includes every C++ one |
| `src/` | Implementation (`core/`, `format/`, `match/`, `exe/`, `transform/`, `engine/`, `inplace/`, `tree/`, and `capi/`, the C interface), and `weld.cppm`, the module |
| `tools/weld/` | The command-line tool |
| `bindings/` | Python, Rust, C#, Go, Java, Node.js and Swift bindings over the shared library, with their tests |
| `examples/` | Small programs that apply a patch as it arrives, update a folder with rollback, and give the shared library an allocator; the tests run them |
| `docs/` | The user documentation |
| `tests/unit/` | GoogleTest unit tests and the module smoke test |
| `tests/capi/` | The C interface compiled as C99 and run, the shared library's exports and its allocator |
| `tests/data/` | Small file pairs, their patches, and the scripts that make the pairs |
| `tests/fuzz/` | libFuzzer targets and their seed corpora |
| `tests/consumer/` | A project that uses the installed package, or builds weld as a subproject through `add_subdirectory` or FetchContent, built by the `consumer_*` tests |
| `tests/tool/` | Tests of the command-line tool |
| `tests/exe/` | Tools for executables: a decoder check against llvm-objdump, reference counts, predicted old, patches for a given map, apply cost |
| `.devcontainer/` | A Fedora 44 dev container with CI's Linux tools and weld's dependencies built ahead |
| `scripts/` | `check.sh` and `check.ps1`, which run the key presets before a commit, `package.sh`, which packs the tool for a release, and `python-wheel.sh`, which packs the Python wheels |
| `cmake/` | Toolchain checks, warnings and sanitisers, package config template, coverage report, a vcpkg triplet for WebAssembly |
| `third_party/zstd/` | zstd 1.6.0's decoder sources, built a second time for BMI2 |
| `.github/workflows/` | CI on GitHub-hosted runners for pull requests and pushes: formatting and layout, every preset on Windows and Linux, the bindings, the dev container and the platforms of `BUILDING.md`; `release.yml`, which builds the tool for a tag and drafts its release; and `python.yml`, which builds the Python wheels and, started by hand, uploads them |

## Conduct and licence

Everyone taking part follows the [code of conduct](CODE_OF_CONDUCT.md). Contributions are under the project's
[MIT licence](LICENSE).
