#!/usr/bin/env python3
"""Submit files to VirusTotal (API v3) and print the analysis map.

Stand-in for crazy-max/ghaction-virustotal on venues that cannot run GitHub
actions (the Jenkins release rehearsal). It writes the same `analysis` output
the action does, which scripts/ci/check-virustotal.sh consumes as VT_ANALYSIS:

    <file>=https://www.virustotal.com/gui/file-analysis/<id>/detection,<file>=...

<file> is the path exactly as given on the command line (a shell glob such as
release-candidate-scan/objects/* expands to the same strings the action's
`files:` glob matches), so check-virustotal.sh resolves it with its aliases.

Upload protocol: files up to 32 MB are POSTed to /files; larger files (our
binaries are ~350 MB, the VT large-file ceiling is 650 MB) first obtain a
one-shot URL from GET /files/upload_url and POST there. Requests are spaced
by --request-interval seconds (free API: 4 per minute, so 15) and a 429, a 5xx
or a transport failure is retried with exponential backoff.

The key comes from VT_API_KEY only. It is handed to curl through a 0600 config
file, never on the command line, so it is not visible in `ps`.

Environment:
  VT_API_KEY             required unless --dry-run
  VT_API_BASE            API root (default https://www.virustotal.com/api/v3);
                         the key is only sent to https hosts under
                         virustotal.com unless this is overridden
  VT_LARGE_FILE_BYTES    size above which upload_url is used (default 32 MiB)
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile
import time
import urllib.parse

DEFAULT_API = "https://www.virustotal.com/api/v3"
MAX_BYTES = 650 * 1024 * 1024
LARGE_BYTES = 32 * 1024 * 1024
MAX_ATTEMPTS = 8
BACKOFF_START = 30
BACKOFF_CAP = 300


class SubmitError(Exception):
    pass


class Client:
    def __init__(self, api_base: str, key: str, interval: int, tmp: pathlib.Path):
        self.api_base = api_base.rstrip("/")
        self.custom_base = api_base.rstrip("/") != DEFAULT_API
        self.interval = interval
        self.last_request = 0.0
        self.tmp = tmp
        # The key lives only in this 0600 file; curl reads it with --config.
        self.config = tmp / "curl.conf"
        fd = os.open(self.config, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
        with os.fdopen(fd, "w") as handle:
            handle.write('header = "x-apikey: %s"\n' % key.replace("\\", "\\\\").replace('"', '\\"'))

    def _trusted(self, url: str) -> bool:
        if self.custom_base:
            return True
        parts = urllib.parse.urlsplit(url)
        host = parts.hostname or ""
        return parts.scheme == "https" and (host == "virustotal.com" or host.endswith(".virustotal.com"))

    def request(self, url: str, form_file: pathlib.Path | None = None) -> dict:
        if not self._trusted(url):
            raise SubmitError(f"refusing to send the API key to {url}")
        delay = BACKOFF_START
        last = "no attempt"
        for attempt in range(1, MAX_ATTEMPTS + 1):
            wait = self.last_request + self.interval - time.monotonic()
            if wait > 0:
                time.sleep(wait)
            self.last_request = time.monotonic()
            body = self.tmp / "response.json"
            command = [
                "curl", "--silent", "--show-error", "--config", str(self.config),
                "--output", str(body), "--write-out", "%{http_code}",
                "--connect-timeout", "30",
            ]
            if form_file is not None:
                command += ["--max-time", "3600", "--form", f"file=@{form_file};filename={form_file.name}"]
            else:
                command += ["--max-time", "120"]
            command.append(url)
            result = subprocess.run(command, capture_output=True, text=True, check=False)
            code = result.stdout.strip()
            if result.returncode == 0 and code.startswith("2"):
                try:
                    return json.loads(body.read_text(encoding="utf-8"))
                except (OSError, ValueError) as error:
                    raise SubmitError(f"unparseable VirusTotal response from {url}: {error}") from error
            if result.returncode == 0 and code != "429" and not code.startswith("5"):
                snippet = body.read_text(encoding="utf-8", errors="replace")[:300] if body.exists() else ""
                raise SubmitError(f"VirusTotal rejected the request (HTTP {code}): {snippet}")
            last = f"HTTP {code}" if result.returncode == 0 else f"curl exit {result.returncode}: {result.stderr.strip()[:200]}"
            print(f"vt-submit: attempt {attempt}/{MAX_ATTEMPTS} failed ({last}); retrying in {delay}s", file=sys.stderr)
            time.sleep(delay)
            delay = min(delay * 2, BACKOFF_CAP)
        raise SubmitError(f"VirusTotal request failed after {MAX_ATTEMPTS} attempts: {last}")

    def submit(self, path: pathlib.Path, large_bytes: int) -> str:
        size = path.stat().st_size
        if size > MAX_BYTES:
            raise SubmitError(f"{path} is {size} bytes, above the 650 MB VirusTotal ceiling")
        if size > large_bytes:
            upload = self.request(f"{self.api_base}/files/upload_url")
            url = upload.get("data")
            if not isinstance(url, str) or not url:
                raise SubmitError("VirusTotal upload_url response carries no URL")
        else:
            url = f"{self.api_base}/files"
        data = self.request(url, form_file=path).get("data")
        if not isinstance(data, dict) or data.get("type") != "analysis" or not isinstance(data.get("id"), str):
            raise SubmitError(f"VirusTotal upload of {path} did not return an analysis id")
        return data["id"]


def analysis_url(analysis_id: str) -> str:
    return f"https://www.virustotal.com/gui/file-analysis/{urllib.parse.quote(analysis_id, safe='=+-_')}/detection"


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description="Submit files to VirusTotal and print the analysis map.")
    parser.add_argument("files", nargs="+", type=pathlib.Path)
    parser.add_argument("--output", type=pathlib.Path, help="also write the map to this file")
    parser.add_argument("--request-interval", type=int, default=15, help="seconds between API requests (default 15)")
    parser.add_argument("--dry-run", action="store_true", help="no network: print what would be uploaded with fake ids")
    args = parser.parse_args(argv[1:])

    files = list(args.files)
    seen = set()
    for path in files:
        if not path.is_file() or path.is_symlink():
            raise SubmitError(f"not a regular file: {path}")
        if str(path) in seen:
            raise SubmitError(f"duplicate input: {path}")
        seen.add(str(path))
    large_bytes = int(os.environ.get("VT_LARGE_FILE_BYTES", str(LARGE_BYTES)))

    entries = []
    if args.dry_run:
        for path in files:
            size = path.stat().st_size
            route = "upload_url" if size > large_bytes else "files"
            fake = hashlib.sha256(str(path).encode()).hexdigest()[:32]
            print(f"vt-submit: [dry-run] would upload {path} ({size} bytes) via /{route}", file=sys.stderr)
            entries.append(f"{path}={analysis_url('DRYRUN' + fake)}")
    else:
        key = os.environ.get("VT_API_KEY", "")
        if not key:
            raise SubmitError("VT_API_KEY is not set")
        tmp = pathlib.Path(tempfile.mkdtemp(prefix="vt-submit-"))
        try:
            client = Client(os.environ.get("VT_API_BASE", DEFAULT_API), key, args.request_interval, tmp)
            for index, path in enumerate(files, 1):
                print(f"vt-submit: [{index}/{len(files)}] uploading {path} ({path.stat().st_size} bytes)", file=sys.stderr)
                entries.append(f"{path}={analysis_url(client.submit(path, large_bytes))}")
        finally:
            shutil.rmtree(tmp, ignore_errors=True)

    result = ",".join(entries)
    if args.output:
        args.output.write_text(result + "\n", encoding="utf-8")
    print(result)
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv))
    except SubmitError as error:
        print(f"vt-submit: {error}", file=sys.stderr)
        sys.exit(1)
