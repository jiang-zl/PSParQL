"""Decode projected vertex IDs and atomically publish one JSON array per SELECT job."""
import json
import logging
import os
import subprocess
import sys
from collections import OrderedDict

from storage import APIError, readonly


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

    def __enter__(self):
        self.out = self.partial.open("xb")
        try:
            self.out.write(b"[")
        except OSError:
            self.out.close()
            raise
        return self

    def append(self, row):
        if self.count:
            self.out.write(b",")
        self.out.write(json.dumps(row, ensure_ascii=False, separators=(",", ":")).encode("utf-8"))
        self.count += 1

    def __exit__(self, exc_type, exc, tb):
        try:
            if exc_type is None:
                self.out.write(b"]")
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
