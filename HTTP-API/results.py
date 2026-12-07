"""Decode projected vertex IDs and atomically publish one JSON array per SELECT job."""
import hashlib
import io
import json
import logging
import os
import subprocess
import sys
import tempfile
from collections import OrderedDict
from contextlib import contextmanager, ExitStack

from storage import APIError, readonly, stream_digest


def count_value(count, term_format):
    return count if term_format == "value" else f'"{count}"^^<http://www.w3.org/2001/XMLSchema#integer>'


def row_bytes(row):
    return json.dumps(row, ensure_ascii=False, separators=(",", ":")).encode("utf-8")


class RowDecoder:
    cache_budget = 4 << 20
    block_budget = 1 << 20

    def __init__(self, dictionary, converter, term_format):
        self.db = readonly(dictionary)
        self.converter = converter
        self.canonical = term_format == "ntriples"
        self.cache = OrderedDict()
        self.cache_bytes = 0

    def close(self):
        self.db.close()

    def values(self, tokens):
        if self.canonical:
            return tokens
        proc = subprocess.run([self.converter, "--values"], input=("\n".join(tokens) + "\n").encode(),
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        if proc.returncode:
            raise APIError(500, "RESULT_DECODE_FAILED", "Cannot decode a term in this database version")
        data, pos, values = proc.stdout, 0, []
        for _ in tokens:
            colon = data.find(b":", pos, pos + 24)
            if colon < 0 or not data[pos:colon].isdigit():
                raise ValueError("Malformed RDF value frame")
            end = colon + 1 + int(data[pos:colon])
            if end > len(data):
                raise ValueError("Incomplete RDF value frame")
            values.append(data[colon + 1:end].decode("utf-8"))
            pos = end
        if pos != len(data):
            raise ValueError("Unexpected data after RDF values")
        return values

    def lookup(self, ids, *, sizes=False):
        field = "length(CAST(term AS BLOB))" if sizes else "term"
        for begin in range(0, len(ids), 500):
            chunk = ids[begin:begin + 500]
            marks = ",".join("?" for _ in chunk)
            yield from self.db.execute(f"SELECT id,{field} FROM terms WHERE ns=0 AND id IN ({marks})", chunk)

    def remember(self, i, value, token_size):
        cost = sys.getsizeof(value) + 192  # key, cache entry and LRU bookkeeping
        if cost > self.cache_budget:
            return
        while self.cache_bytes + cost > self.cache_budget:
            _, (_, _, evicted) = self.cache.popitem(last=False)
            self.cache_bytes -= evicted
        self.cache[i] = (value, token_size, cost)
        self.cache_bytes += cost

    def decode_block(self, names, rows, ids, sizes):
        values, missing = {}, []
        for i in ids:
            if i in self.cache:
                values[i] = self.cache[i][0]
                self.cache.move_to_end(i)
            else:
                missing.append(i)
        # Even a single very wide row can contain multiple large literals.
        # Decode each oversized term individually, retaining just what this row needs.
        pos = 0
        while pos < len(missing):
            end, size = pos + 1, sizes[missing[pos]]
            while end < len(missing) and size + sizes[missing[end]] <= self.block_budget:
                size += sizes[missing[end]]
                end += 1
            records = list(self.lookup(missing[pos:end]))
            if len(records) != end - pos:
                raise APIError(500, "SNAPSHOT_MISMATCH", "A projected ID is absent from the version dictionary")
            keys, terms = zip(*records)
            for i, value in zip(keys, self.values(terms)):
                values[i] = value
                self.remember(i, value, sizes[i])
            pos = end
        for row in rows:
            yield {name: values[i] if i >= 0 else None for name, i in zip(names, row)}

    def decode(self, names, rows):
        needed = {i for row in rows for i in row if i >= 0}
        sizes = {i: self.cache[i][1] for i in needed if i in self.cache}
        sizes.update(self.lookup(sorted(needed - sizes.keys()), sizes=True))
        if len(sizes) != len(needed):
            raise APIError(500, "SNAPSHOT_MISMATCH", "A projected ID is absent from the version dictionary")
        begin, size, ids = 0, 0, set()
        for pos, row in enumerate(rows):
            row_ids = {i for i in row if i >= 0}
            added = sum(sizes[i] for i in row_ids - ids)
            if pos > begin and size + added > self.block_budget:
                yield from self.decode_block(names, rows[begin:pos], ids, sizes)
                begin, size, ids = pos, 0, set()
                added = sum(sizes[i] for i in row_ids)
            ids.update(row_ids)
            size += added
        yield from self.decode_block(names, rows[begin:], ids, sizes)


class ResultArray:
    def __init__(self, directory, job_id):
        self.directory = directory
        self.partial = directory / (job_id + ".part")
        self.path = directory / (job_id + ".json")
        self.count = self.size = 0
        self.checksum = hashlib.sha256()

    def write(self, data):
        self.out.write(data)
        self.checksum.update(data)

    def __enter__(self):
        self.out = self.partial.open("xb")
        try:
            self.write(b"[")
        except OSError:
            self.out.close()
            raise
        return self

    def append(self, row):
        if self.count:
            self.write(b",")
        self.write(row_bytes(row))
        self.count += 1

    def __exit__(self, exc_type, exc, tb):
        try:
            if exc_type is None:
                self.write(b"]")
                self.out.flush()
                os.fsync(self.out.fileno())
                self.size = self.out.tell()
        finally:
            self.out.close()
        if exc_type is None:
            self.partial.replace(self.path)
            fd = os.open(self.directory, os.O_RDONLY)
            try:
                os.fsync(fd)
            finally:
                os.close(fd)

    def discard(self):
        for path in (self.partial, self.path):
            try:
                path.unlink(missing_ok=True)
            except OSError:
                logging.warning("Unable to remove unpublished SELECT result %s", path, exc_info=True)


def legacy_rows(source):
    """Read the old writer's compact JSON array, holding at most a block or one large row."""
    if source.read(1) != "[":
        raise ValueError("Expected a saved result array")
    decoder = json.JSONDecoder()
    block = 64 * 1024
    buf, pos = source.read(block), 0
    if buf == "]":
        return
    while True:
        try:
            row, end = decoder.raw_decode(buf, pos)
        except json.JSONDecodeError:
            tail = buf[pos:]
            extra = source.read(max(block, len(tail)))
            if not extra:
                raise
            buf, pos = tail + extra, 0
            continue
        yield row
        if end == len(buf):
            buf, end = source.read(block), 0
        separator = buf[end:end + 1]
        pos = end + 1
        if separator == "]" and pos == len(buf) and not source.read(1):
            return
        if separator != ",":
            raise ValueError("Unexpected data in saved result array")


def convert_legacy(source, dest, job):
    # Old jobs stored bare keys, and COUNT(*) stored its scalar in match_count.
    # Reformat only the response. Its original snapshot may no longer be active.
    old = job["variables"]
    names = ["?" + name for name in old]
    expected = job["match_count"]
    dest.write(b"[")
    count, scalar = 0, False
    for row in legacy_rows(source):
        if (not isinstance(row, dict) or list(row) != old
                or any(v is not None and not isinstance(v, str) for v in row.values())):
            raise ValueError("Unexpected columns in saved SELECT result")
        if count:
            dest.write(b",")
        elif len(old) == 1:
            scalar = row[old[0]] == count_value(expected, job["term_format"])
        dest.write(row_bytes(dict(zip(names, row.values()))))
        count += 1
    dest.write(b"]")
    if str(count) != expected and not (count == 1 and scalar):
        raise ValueError("Saved row count differs from its catalog entry")
    job.update(variables=names, match_count=str(count))


@contextmanager
def open_result(path, job, size):
    checksum = job.pop("_result_sha256", None)
    with ExitStack() as files:
        try:
            rows = files.enter_context(path.open("rb"))
            if os.fstat(rows.fileno()).st_size != size:
                raise ValueError("Saved SELECT result size changed")
            if checksum is None:
                text = files.enter_context(io.TextIOWrapper(rows, encoding="utf-8"))
                rows = files.enter_context(tempfile.TemporaryFile())
                convert_legacy(text, rows, job)
                size = rows.tell()
            elif stream_digest(rows) != checksum:
                raise ValueError("Saved SELECT result checksum changed")
            rows.seek(0)
        except (OSError, ValueError) as exc:
            raise APIError(500, "RESULT_UNAVAILABLE", f"Cannot read the saved SELECT result: {exc}") from exc
        yield rows, size
