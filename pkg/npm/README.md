# codebase-memory-cli

`codebase-memory-cli` is the npm distribution wrapper for Codebase Memory CLI,
a local CLI-first fork and C port of Codebase Memory MCP. The fork removes the
third-party MCP server surface for workplaces where such servers are not
permitted.

The package downloads and verifies the native runtime set for the current platform, then exposes the `codebase-memory-cli` executable on `PATH`.

## Installation

```bash
npm install -g codebase-memory-cli
```

To update an npm installation, run `npm install -g codebase-memory-cli@latest`.

## Quick start

From a repository:

```bash
codebase-memory-cli index .
codebase-memory-cli status
codebase-memory-cli search "ClaimValidator"
codebase-memory-cli snippet ClaimValidator.validate
codebase-memory-cli trace ClaimValidator.validate --direction both
```

For scripts and agents, request stable machine-readable output with `--json` where supported:

```bash
codebase-memory-cli search "ClaimValidator" --json
```

Running `codebase-memory-cli --help` shows the installed command surface. Operational failures return a non-zero exit status.

## Agent integrations

Install compatible skills and durable instructions for detected coding agents:

```bash
codebase-memory-cli install --skip-binary
```

Inspect those changes with `codebase-memory-cli install --plan`. To opt into CLI-owned
hooks, run `codebase-memory-cli install-hooks`. Preview those changes with
`codebase-memory-cli install-hooks --plan`. For MiniMax Code, add
`--clients=minimax-code` when installing skills and instructions.

## Supported platforms

| OS | Architecture |
|---|---|
| macOS | amd64 |
| Linux | amd64 |
| Windows | amd64 |

No prebuilt arm64 binary is published; on arm64, build from source.

## Documentation

The source repository and full documentation are at https://github.com/ngallodev/codebase-memory-cli.

## Uninstall

Uninstall keeps project indexes by default, including with `--yes`, `--no`, or noninteractive input. Use `--delete-indexes` to remove them explicitly; `--dry-run` previews the changes.

## License

MIT
