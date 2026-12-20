# Copyright (C) 2026 Veritaware
# SPDX-License-Identifier: GPL-2.0-or-later
"""Back up a single shared journal or recover it into a new private directory."""

import argparse
import asyncio
import hashlib
import json
import os
import shutil
import sqlite3
import tempfile
from contextlib import closing
from pathlib import Path

from documents import Document, digest


def checksum(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def sync_dir(path):
    fd = os.open(path, os.O_DIRECTORY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def write(path, data):
    with path.open("xb") as stream:
        stream.write(data)
        stream.flush()
        os.fsync(stream.fileno())


def journal(state, name):
    if not name:
        raise ValueError("Missing document ID")
    return state / digest(name.encode()) / "journal.db"


def snapshot(source, output):
    # A file copy can omit the current WAL. Pin a single read transaction
    # so even a steady stream of new commits cannot restart the backup.
    if source.is_symlink() or source.parent.is_symlink() or not source.is_file():
        raise ValueError("Expected a regular journal")
    with (
        closing(
            sqlite3.connect(source.absolute().as_uri() + "?mode=ro", uri=True)
        ) as live,
        closing(sqlite3.connect(output)) as copy,
    ):
        live.execute("BEGIN")
        live.execute("SELECT max(rev) FROM edits").fetchone()
        live.backup(copy, pages=256)
        if copy.execute("PRAGMA journal_mode=DELETE").fetchone() != ("delete",):
            raise ValueError("Could not consolidate backup")
    with output.open("rb") as file:
        os.fsync(file.fileno())


def prepare(database, directory):
    # Only rewrite paths and export bookkeeping in a disposable copy. No
    # checkpoint or project path from the source database is ever opened.
    with closing(sqlite3.connect(database)) as db, db:
        if db.execute("PRAGMA integrity_check").fetchall() != [("ok",)]:
            raise ValueError("Corrupt journal")
        [(source, initial)] = db.execute("SELECT source,bytes FROM original")
        path = directory / Path(source).name
        if path.suffix not in (".ase", ".aseprite"):
            raise ValueError("Invalid document filename")
        latest = 0
        rows = db.execute("SELECT rev,author,op,data FROM edits ORDER BY rev")
        for expected, (rev, author, op, raw) in enumerate(rows, 1):
            event = json.loads(raw)
            if rev != expected or (rev, author, op) != (
                event["revision"],
                event["author"],
                event["op"],
            ):
                raise ValueError("Inconsistent journal receipt")
            latest = rev
        exported = db.execute("SELECT max(revision) FROM exports").fetchone()[0]
        if exported is None or exported > latest:
            raise ValueError("Missing exported revision")
        write(path, initial)
        db.execute("UPDATE original SET source=?", (str(path),))
        db.execute("DELETE FROM exports")
        db.execute("INSERT INTO exports VALUES(1,0,?,0)", (digest(initial),))
        return path


async def replay(worker, database, name, directory, expected=None):
    copy = journal(directory / "state", name)
    copy.parent.mkdir(parents=True, mode=0o700)
    shutil.copyfile(database, copy)
    if expected and checksum(copy) != expected["journalHash"]:
        raise ValueError("Journal checksum mismatch")
    path = prepare(copy, directory)
    doc = Document(worker, path, copy.parent)
    try:
        await doc.start()
        rev = len(doc.history)
        identity = {
            "document": name,
            "filename": path.name,
            "generation": doc.generation,
            "revision": rev,
            "head": doc.history[-1]["chain"] if rev else doc.initial_hash,
        }
        if expected and any(expected[key] != value for key, value in identity.items()):
            raise ValueError("Backup identity or history mismatch")
        # The worker reopens and validates its output before publication.
        await doc.request(
            "recovery",
            ["export"],
            {"action": "save", "generation": doc.generation, "expectedRevision": rev},
        )
        if doc.saved != rev or checksum(path) != doc.disk_hash:
            raise ValueError("Incomplete recovery")
        return path, identity
    finally:
        await doc.close()
        doc.db.close()
        doc.guard.close()


async def backup(worker, state, name, destination):
    destination = destination.absolute()
    destination.mkdir(mode=0o700)
    database = destination / "journal.db"
    snapshot(journal(state, name), database)
    with tempfile.TemporaryDirectory(dir=destination) as staging:
        path, identity = await replay(worker, database, name, Path(staging))
        os.rename(path, destination / "latest.aseprite")
    manifest = dict(
        identity,
        version=1,
        journalHash=checksum(database),
        imageHash=checksum(destination / "latest.aseprite"),
    )
    sync_dir(destination)
    write(destination / "manifest.json", json.dumps(manifest, indent=2).encode())
    sync_dir(destination)
    sync_dir(destination.parent)
    return manifest


async def restore(worker, source, destination):
    manifest = json.loads((source / "manifest.json").read_bytes())
    if manifest["version"] != 1:
        raise ValueError("Unknown backup version")
    if checksum(source / "latest.aseprite") != manifest["imageHash"]:
        raise ValueError("Image checksum mismatch")
    destination = destination.absolute()
    destination.mkdir(mode=0o700)
    name = manifest["document"]
    # Publish both the file and journal with one rename. A partial replay
    # must never expose a usable project path or state directory.
    final = destination / "recovered"
    with tempfile.TemporaryDirectory(dir=destination) as staging:
        stage = Path(staging)
        path, identity = await replay(
            worker, source / "journal.db", name, stage, manifest
        )
        project = final / path.name
        db_path = journal(stage / "state", name)
        with closing(sqlite3.connect(db_path)) as db, db:
            db.execute("PRAGMA synchronous=FULL")
            db.execute("UPDATE original SET source=?", (str(project),))
        sync_dir(db_path.parent)
        sync_dir(stage / "state")
        sync_dir(stage)
        os.rename(stage, final)
    sync_dir(destination)
    sync_dir(destination.parent)
    return dict(identity, path=str(project), state=str(final / "state"))


if __name__ == "__main__":
    os.umask(0o077)
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(required=True)
    for handler in (backup, restore):
        sub = commands.add_parser(handler.__name__)
        sub.set_defaults(handler=handler)
        sub.add_argument("worker", type=Path)
        if handler is backup:
            sub.add_argument("state", type=Path)
            sub.add_argument("name")
        else:
            sub.add_argument("source", type=Path)
        sub.add_argument("destination", type=Path)
    args = vars(parser.parse_args())
    action = args.pop("handler")
    print(json.dumps(asyncio.run(action(**args)), indent=2))
