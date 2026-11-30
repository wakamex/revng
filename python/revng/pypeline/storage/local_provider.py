#
# This file is distributed under the MIT License. See LICENSE.md for details.
#

from __future__ import annotations

import enum
import json
import os
import re
import shutil
import sqlite3
import zlib
from collections import Counter, defaultdict
from collections.abc import Buffer
from contextlib import asynccontextmanager
from datetime import datetime, timezone
from pathlib import Path, PurePath
from tempfile import TemporaryDirectory
from typing import AsyncGenerator, Collection, Mapping, cast
from urllib.parse import parse_qsl, urlsplit
from uuid import uuid4

import yaml

from revng.pypeline import cache_version as version
from revng.pypeline.model import Model, ModelDiff, ModelPathSet
from revng.pypeline.object import ObjectID
from revng.pypeline.pipeline import Pipeline
from revng.pypeline.task.pipe import PipeCustomInvalidation
from revng.pypeline.utils import Locked, crypto_hash
from revng.pypeline.utils.db_migrator import DBMigrator
from revng.pypeline.utils.logger import pypeline_logger
from revng.pypeline.utils.pipeline import NodeDefinition, get_pipeline_description
from revng.pypeline.utils.pipeline import pipeline_node_definitions
from revng.pypeline.utils.registry import get_singleton

from .file_provider import FileRequest
from .storage_provider import ContainerLocation, FileStorageEntry, InvalidatedObjects, LockType
from .storage_provider import ObjectsToInvalidate, PipeDependencies, ProjectID, ProjectMetadata
from .storage_provider import SetModelResult, StorageProvider, StorageProviderFactory
from .util import _OBJECTID_MAXSIZE, check_kind_structure, check_object_id_supported_by_sql
from .util import compute_hash, string_is_filename

# This is a binary mask that will be used for invalidation, thanks to the
# binary structure of ObjectID, all children are guaranteed to have the parent
# prefixed, so, to check for all children the check will be
# target_object_id <= checked_object_id <= CONCAT(target_object_id, _OBJECTID_MASK)  # noqa: E800
_OBJECTID_MASK = f"x'{"ff" * _OBJECTID_MAXSIZE}'"

# Regex that matches a UUIDv4 (which is used for `ProjectID`s)
UUID_RE = re.compile(r"^[0-9a-f]{8}(?:-[0-9a-f]{4}){3}-[0-9a-f]{12}$")

CREATE_TABLE_INVALIDATE = """
CREATE TEMPORARY TABLE model_paths_{uuid}(
    path   TEXT NOT NULL
) STRICT;

CREATE TEMPORARY TABLE additional_objects_{uuid}(
    savepoint_id_start   INT NOT NULL,
    savepoint_id_end     INT NOT NULL,
    container_id         TEXT NOT NULL,
    configuration_hash   TEXT NOT NULL,
    object_id            BLOB NOT NULL,
    PRIMARY KEY (savepoint_id_start, savepoint_id_end, container_id,
                 configuration_hash, object_id)
) STRICT;

CREATE TEMPORARY TABLE invalidated_objects_{uuid}(
    object_row_id   INT NOT NULL
) STRICT;
"""

HAS_QUERY = """
SELECT object_id FROM objects
WHERE
  savepoint_id = ?
  AND container_id = ?
  AND configuration_hash = ?
  AND object_id IN ({id_list})"""

GET_QUERY = """
SELECT object_id, content, chunk_count FROM objects
WHERE
  savepoint_id = ?
  AND container_id = ?
  AND configuration_hash = ?
  AND object_id IN ({id_list})"""

PUT_QUERY = """
REPLACE INTO objects(savepoint_id, container_id, configuration_hash, object_id,
 object_id_string, content)
VALUES (?, ?, ?, ?, ?, ?)
"""

PUT_DEPENDENCIES_QUERY = "INSERT OR IGNORE INTO dependencies VALUES (?, ?)"

# SQLite cannot store a single value larger than about 2 GiB, and its default
# per-value limit is about 0.93 GiB. Object content above this size is stored
# across several rows of `object_chunks` instead of inline in `objects`, and
# reassembled on read. 256 MiB stays well under the default limit.
# REVNG_OBJECT_CHUNK_SIZE overrides it, so a small run can exercise the chunk
# path with a low threshold.
CHUNK_SIZE = int(os.environ.get("REVNG_OBJECT_CHUNK_SIZE", 256 * 1024 * 1024))

PUT_CHUNKED_QUERY = """
REPLACE INTO objects(savepoint_id, container_id, configuration_hash, object_id,
 object_id_string, content, chunk_count)
VALUES (?, ?, ?, ?, ?, ?, ?)
"""

PUT_CHUNK_QUERY = """
REPLACE INTO object_chunks(savepoint_id, container_id, configuration_hash,
 object_id, chunk_index, content)
VALUES (?, ?, ?, ?, ?, ?)
"""

DELETE_CHUNKS_FOR_KEY = """
DELETE FROM object_chunks
WHERE savepoint_id = ? AND container_id = ? AND configuration_hash = ?
  AND object_id = ?
"""

GET_CHUNKS_QUERY = """
SELECT content FROM object_chunks
WHERE savepoint_id = ? AND container_id = ? AND configuration_hash = ?
  AND object_id = ?
ORDER BY chunk_index
"""

# The project keeps a copy of the model as of its last save, to tell an edit
# of the model file from the pipeline's own writes. sqlite limits a value to a
# billion bytes, which a large binary's model exceeds, so the copy is stored
# compressed; the prefix tells it from a copy stored before compression.
_COMPRESSED_MODEL_PREFIX = b"revng-zlib:"


def _encode_model_copy(model_bytes: bytes) -> bytes:
    return _COMPRESSED_MODEL_PREFIX + zlib.compress(model_bytes, 1)


def _decode_model_copy(stored: bytes) -> bytes:
    if stored.startswith(_COMPRESSED_MODEL_PREFIX):
        return zlib.decompress(stored[len(_COMPRESSED_MODEL_PREFIX) :])
    return stored


# Remove chunks whose owning object no longer exists (after any delete from
# `objects`).
DELETE_ORPHAN_CHUNKS = """
DELETE FROM object_chunks
WHERE (savepoint_id, container_id, configuration_hash, object_id) NOT IN
  (SELECT savepoint_id, container_id, configuration_hash, object_id FROM objects)
"""

# Invalidation queries, these takes care, given populated tables `model_paths`
# and `additional_objects`, to remove all the applicable entries from the DB.
# The structure is such that only the invalidation data is returned to python,
# everything else lives exclusively on the DB; this saves up in round-trips.
# Invalidation happens with 3 queries:
# 1. Match the entries from the `objects` table that need to be removed (see
#    below), store their `rowid` in the `invalidated_objects` temporary table
# 2. Delete from the `dependencies` table all the entries that have been
#    generated by objects from (1). Since we already recorded which objects we
#    want to delete the entries from this table are no longer needed.
# 3. Actually delete the entries from the `objects` table and return the list
#    to python. This is in a separate variable due to technical reasons.
#
# The logic that decides, given a set of `model_paths` and
# `additional_objects`, which entries from `objects` will be delete is as
# follows:
# 1. Have the savepoint be in the savepoint range of the dependency
# 2. Have the configuration_hash match
# 3. Have the object_id be related to the dependency, this means that, either:
#    1. The objects.object_id is the same or a child of dependencies.object_id
#       This is simplified by the structure of ObjectID, so this becomes a
#       range comparison
#       `dependencies.object_id <= objects.object_id <= (dependencies.object_id + mask)`
#    2. The object.object_id is a parent of dependencies.object_id. In the
#       general case this would require generating the query dynamically. For
#       the time being this is specialized for the current structure where
#       there's only children of root, so the check becomes:
#       `dependencies.object_id != x'' AND objects.object_id = x''`
#
# Both statements are written so that SQLite drives them from the few matched
# rows and looks the rest up by index: a join whose condition is an OR, or
# that constrains only the first column of the `dependencies` key, scans the
# whole table for every matched row, which made invalidating the functions of
# a binary take hours.
# * The two alternatives of the object_id condition above are the two halves
#   of a UNION, each reading the matched dependencies first and finding the
#   objects by `object_id`.
# * Joining the existing (savepoint_id_start, savepoint_id_end) pairs lets the
#   lookup of each invalidated object's dependencies use the whole key prefix
#   up to `object_id`.
INVALIDATE_QUERY = """
WITH matched_dependencies AS (
        SELECT savepoint_id_start, savepoint_id_end, configuration_hash, object_id
        FROM dependency_paths AS paths
        JOIN dependencies ON dependencies.path_id = paths.id
        JOIN dependency_keys ON dependency_keys.id = dependencies.key_id
        WHERE paths.path IN (SELECT path FROM model_paths_{uuid})
    UNION
        SELECT savepoint_id_start, savepoint_id_end, configuration_hash, object_id
        FROM additional_objects_{uuid}
)
INSERT INTO invalidated_objects_{uuid}
    SELECT objects.rowid
    FROM matched_dependencies AS dependencies
    CROSS JOIN objects INDEXED BY object_id_on_object
    WHERE objects.object_id >= dependencies.object_id
          AND objects.object_id <= CAST((dependencies.object_id || {objectid_mask}) AS BLOB)
          AND objects.configuration_hash = dependencies.configuration_hash
          AND objects.savepoint_id >= dependencies.savepoint_id_start
          AND objects.savepoint_id <= dependencies.savepoint_id_end
  UNION
    SELECT objects.rowid
    FROM matched_dependencies AS dependencies
    CROSS JOIN objects INDEXED BY object_id_on_object
    WHERE dependencies.object_id != x''
          AND objects.object_id = x''
          AND objects.configuration_hash = dependencies.configuration_hash
          AND objects.savepoint_id >= dependencies.savepoint_id_start
          AND objects.savepoint_id <= dependencies.savepoint_id_end
;

DELETE FROM dependencies
WHERE key_id in (
    SELECT DISTINCT dependencies.id
    FROM (
        SELECT savepoint_id, container_id, configuration_hash, object_id
        FROM objects
        WHERE rowid IN (SELECT object_row_id FROM invalidated_objects_{uuid})
    ) AS invalidated_objects
    CROSS JOIN (
        SELECT DISTINCT savepoint_id_start, savepoint_id_end FROM dependency_keys
    ) AS ranges
    CROSS JOIN dependency_keys AS dependencies
    WHERE
        ranges.savepoint_id_start = invalidated_objects.savepoint_id
        AND dependencies.savepoint_id_start = ranges.savepoint_id_start
        AND dependencies.savepoint_id_end = ranges.savepoint_id_end
        AND dependencies.container_id = invalidated_objects.container_id
        AND dependencies.configuration_hash = invalidated_objects.configuration_hash
        AND dependencies.object_id = invalidated_objects.object_id
);
"""

# Second part of `INVALIDATE_QUERY`, this is a separate variable due to a
# limitation of the `sqlite3` module that does not return result rows when
# `executescript` is used
INVALIDATE_QUERY_2 = """
DELETE FROM objects
WHERE rowid IN (SELECT object_row_id FROM invalidated_objects_{uuid})
RETURNING object_id, container_id, savepoint_id, configuration_hash;
"""


class CursorWrapper:
    """One transaction, which takes the write lock when it begins. Several processes, such as emission processes
    working on different functions of one project, can then share the database: a transaction that read first and
    wrote later could find that another process had written in between and fail with "database is locked", whereas
    an immediate one waits for the lock, up to the connection's timeout."""

    def __init__(self, connection: sqlite3.Connection):
        self.connection = connection
        self.cursor: sqlite3.Cursor | None = None

    def __enter__(self) -> sqlite3.Cursor:
        assert self.cursor is None
        self.cursor = self.connection.cursor()
        self.cursor.execute("BEGIN IMMEDIATE")
        return self.cursor

    def __exit__(self, exc_type, exc_val, exc_tb):
        assert self.cursor is not None
        self.cursor.execute("ROLLBACK" if exc_type is not None else "COMMIT")
        self.cursor.close()
        self.cursor = None
        return False


class Migrator(DBMigrator):
    def __init__(self, cursor: sqlite3.Cursor):
        super().__init__(
            "pypeline",
            PurePath(self.__module__.replace(".", "/")).parent / "local_provider_migrations",
        )
        self._cursor = cursor

    def _create_tables_if_missing(self):
        self._cursor.execute(
            "CREATE TABLE IF NOT EXISTS "
            "migrations(id INT PRIMARY KEY CHECK (id = 0), version INT NOT NULL) STRICT"
        )

    def _get_last_migration(self) -> int:
        self._cursor.execute("SELECT version FROM migrations WHERE id = 0")
        result = self._cursor.fetchone()
        return 0 if result is None else result[0]

    def _apply_migration(self, version: int, body: str):
        self._cursor.executescript(body)
        self._cursor.execute("REPLACE INTO migrations VALUES (0, ?)", (version,))


def _compute_pipeline_hash(pipeline: Pipeline) -> str:
    description = get_pipeline_description(pipeline)
    return compute_hash(json.dumps(description, sort_keys=True).encode())


_FactoryStorage = tuple["LocalStorageProvider", TemporaryDirectory | None]


class LocalStorageProviderFactory(StorageProviderFactory):
    def __init__(self, url: str):
        parsed_url = urlsplit(url)
        assert parsed_url.scheme == "local"
        # Check that netlock (`user:pass@host`), path and fragment (`#frag`) are all empty
        assert (parsed_url.netloc, parsed_url.path, parsed_url.fragment) == ("", "", "")
        query = dict(parse_qsl(parsed_url.query, keep_blank_values=True))
        assert set(query) - {"inline", "temporary", "multiproject"} == set()
        self.inline = "inline" in query
        self.temporary = "temporary" in query
        self.multiproject = "multiproject" in query
        assert ((self.inline or self.multiproject) + self.temporary) <= 1
        self.providers: Locked[dict[ProjectID | None, Locked[_FactoryStorage]]] = Locked({})

    @classmethod
    def scheme(cls) -> str:
        return "local"

    def get_notification_websocket(self) -> str | None:
        return None

    def init(self, directory: Path, overwrite: bool):
        assert not self.multiproject
        model_type = get_singleton(Model)  # type: ignore [type-abstract]
        model_name = model_type.model_name()
        model_path = directory / model_name
        if model_path.exists() and not overwrite:
            return False
        # Create the model file, clobbering any existing one when overwrite is set
        model_path.write_text("")
        return True

    def _find_model(self, project_id: str | None, base_directory: Path) -> Path | None:
        # Figure out how the model should be name
        model_type = get_singleton(Model)  # type: ignore [type-abstract]
        model_name = model_type.model_name()
        if self.multiproject and project_id is not None:
            assert model_name.count(".") in (0, 1)
            if model_name.count(".") == 1:
                model_filename, model_extension = model_name.rsplit(".", 1)
                model_name = f"{model_filename}-{project_id}.{model_extension}"
            else:
                model_name = f"{model_name}-{project_id}"

        # Find the model in the current directory or any of its parents
        directory = base_directory
        while True:
            pypeline_logger.debug_log(f'Searching for model at "{directory / model_name}"')
            if (directory / model_name).exists():
                break
            if directory == directory.parent:
                return None
            directory = directory.parent

        model_path = directory / model_name
        pypeline_logger.debug_log(f'Model "{model_name}" found at "{model_path}"')
        return model_path

    def _create_provider(
        self,
        project_id: str | None,
        base_directory: Path,
        cache_dir: str,
        pipeline_hash: str,
        node_definitions: list[NodeDefinition] | None = None,
    ):
        model_path = self._find_model(project_id, base_directory)
        if model_path is None:
            model_type = get_singleton(Model)  # type: ignore [type-abstract]
            raise FileNotFoundError(f"Model file {model_type.model_name()} not found")
        # Compute the hash of the model path as a tentative unique identifier for the project
        # TODO: we are relying on the *absolute* model path, which means that if the
        # user moves the project around, it will be treated as a different project
        # and caches will be recomputed, and most importantly, if someone deletes
        # the project and creates a new one at the same path, it will reuse the
        # old cache.
        if self.inline:
            cache_path = (model_path.parent / ".cache").resolve()
            cache_path.mkdir(parents=True, exist_ok=True)
            if self.multiproject and project_id is not None:
                # TODO: we could make the database projectID-aware, at that
                #       point we don't need a different file for each projectID
                db_path = cache_path / f"{project_id}-data.sqlite"
            else:
                db_path = cache_path / "data.sqlite"
        else:
            cache_path = Path(cache_dir)
            db_name = crypto_hash(str(model_path)) + ".sqlite"
            db_path = Path(cache_dir) / db_name

        pypeline_logger.debug_log(f'Using DB "{db_path}"')
        provider = LocalStorageProvider(
            db_path, model_path, cache_path, pipeline_hash, node_definitions
        )
        return (provider, None)

    def _create_temporary_provider(self, pipeline_hash: str):
        model_type = get_singleton(Model)  # type: ignore [type-abstract]
        model_name = model_type.model_name()

        temporary_dir = TemporaryDirectory()
        temp_dir_path = Path(temporary_dir.name)
        (temp_dir_path / model_name).touch()
        (temp_dir_path / "cache").mkdir()

        storage_provider = LocalStorageProvider(
            db_path=temp_dir_path / "db.sqlite",
            model_path=temp_dir_path / model_name,
            cache_dir=temp_dir_path / "cache",
            pipeline_hash=pipeline_hash,
        )

        return (storage_provider, temporary_dir)

    @asynccontextmanager
    async def get(
        self,
        base_directory: Path,
        pipeline: Pipeline,
        lock_type: LockType,
        project_id: ProjectID | None,
        token: str | None,
        cache_dir: str | None,
    ) -> AsyncGenerator[StorageProvider]:
        if not self.temporary:
            assert cache_dir is not None, "Cache directory must be provided"
        if project_id is not None and not (self.temporary or self.multiproject):
            raise ValueError("By default LocalStorageProvider supports only one project")
        if project_id is not None and not UUID_RE.match(project_id):
            raise ValueError("ProjectIDs must be UUIDs")

        # Get or create the provider for the given project ID
        async with self.providers() as providers:
            project_provider: Locked[_FactoryStorage] | None = providers.get(project_id)
            # If the provider is not found, create a new one and put it in a lock
            if project_provider is None:
                pipeline_hash = _compute_pipeline_hash(pipeline)
                node_definitions = pipeline_node_definitions(pipeline)
                if self.temporary:
                    project_provider = Locked(self._create_temporary_provider(pipeline_hash))
                else:
                    project_provider = Locked(
                        self._create_provider(
                            project_id,
                            base_directory,
                            cast(str, cache_dir),
                            pipeline_hash,
                            node_definitions,
                        )
                    )
                providers[project_id] = project_provider

        # Release the global lock and acquire the project-specific one so other
        # projects can proceed in parallel
        async with project_provider() as provider:
            yield provider[0]

    def model_path(self, base_directory: Path) -> Path | None:
        return self._find_model(None, base_directory)


class _MetadataUpdate(enum.Enum):
    FETCH = enum.auto()
    OBJECT_SAVE = enum.auto()
    MODEL_SAVE = enum.auto()


class LocalStorageProvider(StorageProvider):
    """StorageProvider implementation with backing sqlite3 db"""

    def __init__(
        self,
        db_path: str | Path,
        model_path: Path,
        cache_dir: Path,
        pipeline_hash: str,
        node_definitions: list[NodeDefinition] | None = None,
    ):
        check_kind_structure()
        self._model_path = model_path
        self._model_directory = self._model_path.parent.resolve()
        self._cache_dir = cache_dir
        self._model_type = get_singleton(Model)  # type: ignore[type-abstract]

        # Transactions are CursorWrapper's, each waiting up to 6 hours for another process's to end: emission
        # processes sharing a project write large batches, and on hl-node one waited more than 10 minutes
        self._connection = sqlite3.connect(db_path, autocommit=True, timeout=6 * 3600)
        self._init_tables()
        self.epoch = self._get_epoch()

        self._check_version_and_pipeline_hash(pipeline_hash, node_definitions)

    def _cursor(self) -> CursorWrapper:
        return CursorWrapper(self._connection)

    def _init_tables(self):
        with self._cursor() as cursor:
            migrator = Migrator(cursor)
            migrator.migrate()

    def _check_version_and_pipeline_hash(
        self, pipeline_hash: str, node_definitions: list[NodeDefinition] | None = None
    ):
        with self._cursor() as cursor:
            cursor.execute("SELECT version, pipeline_hash FROM project WHERE id is 0")
            db_version, db_pipeline_hash = cursor.fetchone()
            cursor.execute(
                "SELECT definition_hash, node_id, savepoint, range_start, range_end"
                " FROM node_definitions"
            )
            stored = [NodeDefinition(h, i, bool(p), s, e) for h, i, p, s, e in cursor.fetchall()]

        if db_version is not None and db_version != version:
            self.prune_objects()
        elif db_pipeline_hash is not None and db_pipeline_hash != pipeline_hash:
            # Without the nodes the objects were stored with, nothing is known to be unchanged
            if node_definitions is None or not stored:
                self.prune_objects()
            else:
                self._renumber_objects(stored, node_definitions)

        # Without the current nodes, the stored ones would describe objects they did not compute
        with self._cursor() as cursor:
            cursor.execute("DELETE FROM node_definitions")
            cursor.executemany(
                "INSERT INTO node_definitions VALUES (?, ?, ?, ?, ?)",
                [
                    (n.node_id, n.definition_hash, int(n.savepoint), n.range_start, n.range_end)
                    for n in node_definitions or []
                ],
            )

        # We either never wrote the version field or we just pruned all objects
        # because of a version mismatch. In both cases write the current
        # version string.
        if db_version != version or db_pipeline_hash != pipeline_hash:
            with self._cursor() as cursor:
                cursor.execute(
                    "UPDATE project SET version = ?, pipeline_hash = ? WHERE id is 0",
                    (version, pipeline_hash),
                )

    def _write_metadata(self, cursor: sqlite3.Cursor, type_: _MetadataUpdate):
        change_column = {
            _MetadataUpdate.FETCH: "last_fetch",
            _MetadataUpdate.OBJECT_SAVE: "last_object_save",
            _MetadataUpdate.MODEL_SAVE: "last_model_save",
        }[type_]

        cursor.execute(
            f"UPDATE project SET {change_column} = ?, epoch = ? WHERE id is 0",
            (datetime.now(timezone.utc).timestamp(), self.epoch),
        )

    def _get_epoch(self) -> int:
        # Try to get the epoch from the DB
        with self._cursor() as cursor:
            cursor.execute("SELECT epoch FROM project WHERE id is 0")
            return cursor.fetchone()[0]

    def has(
        self,
        location: ContainerLocation,
        keys: Collection[ObjectID],
    ) -> list[ObjectID]:
        if len(keys) == 0:
            return []

        # NOTE: possible SQL injection, sqlite has a limit on parameters. If it
        # can't be avoided chunk selects by 999 values
        id_list = ",".join([f"x'{key.to_bytes().hex()}'" for key in keys])
        with self._cursor() as cursor:
            cursor.execute(
                HAS_QUERY.format(id_list=id_list),
                (location.savepoint_id, location.container_id, location.configuration_id),
            )
            result = cursor.fetchall()

        obj_id_type: type[ObjectID] = get_singleton(ObjectID)  # type: ignore[type-abstract]
        return [obj_id_type.from_bytes(x[0]) for x in result]

    def get(
        self,
        location: ContainerLocation,
        keys: Collection[ObjectID],
    ) -> dict[ObjectID, bytes]:
        if len(keys) == 0:
            return {}

        # NOTE: possible SQL injection, sqlite has a limit on parameters. If it
        # can't be avoided chunk selects by 999 values
        id_list = ",".join([f"x'{key.to_bytes().hex()}'" for key in keys])
        with self._cursor() as cursor:
            cursor.execute(
                GET_QUERY.format(id_list=id_list),
                (location.savepoint_id, location.container_id, location.configuration_id),
            )
            result = cursor.fetchall()
            obj_id_type: type[ObjectID] = get_singleton(ObjectID)  # type: ignore[type-abstract]
            out: dict[ObjectID, bytes] = {}
            for object_id, content, chunk_count in result:
                if chunk_count == 0:
                    out[obj_id_type.from_bytes(object_id)] = content
                else:
                    cursor.execute(
                        GET_CHUNKS_QUERY,
                        (
                            location.savepoint_id,
                            location.container_id,
                            location.configuration_id,
                            object_id,
                        ),
                    )
                    out[obj_id_type.from_bytes(object_id)] = b"".join(
                        row[0] for row in cursor.fetchall()
                    )
            return out

    def add_objects(
        self,
        dependencies: list[PipeDependencies],
        objects: Mapping[ContainerLocation, Mapping[ObjectID, Buffer]],
    ) -> None:
        with self._cursor() as cursor:
            # Intern repeated keys and paths within this transaction. The edge
            # table retains every dependency, including exact model paths.
            keys = {}
            paths = {}
            for dependency in dependencies:
                for container_id, object_id, model_path in dependency.dependencies:
                    check_object_id_supported_by_sql(object_id)
                    key = (
                        dependency.savepoints_range.start,
                        dependency.savepoints_range.end,
                        container_id,
                        dependency.configuration,
                        object_id.to_bytes(),
                    )
                    if key not in keys:
                        cursor.execute(
                            "INSERT OR IGNORE INTO dependency_keys "
                            "(savepoint_id_start, savepoint_id_end, container_id, "
                            "configuration_hash, object_id) VALUES (?, ?, ?, ?, ?)",
                            key,
                        )
                        cursor.execute(
                            "SELECT id FROM dependency_keys WHERE savepoint_id_start = ? "
                            "AND savepoint_id_end = ? AND container_id = ? "
                            "AND configuration_hash = ? AND object_id = ?",
                            key,
                        )
                        keys[key] = cursor.fetchone()[0]
                    if model_path not in paths:
                        cursor.execute(
                            "INSERT OR IGNORE INTO dependency_paths(path) VALUES (?)",
                            (model_path,),
                        )
                        cursor.execute(
                            "SELECT id FROM dependency_paths WHERE path = ?", (model_path,)
                        )
                        paths[model_path] = cursor.fetchone()[0]
                    cursor.execute(PUT_DEPENDENCIES_QUERY, (keys[key], paths[model_path]))

                # Save custom dependencies
                for index, container_data in enumerate(dependency.custom_invalidation):
                    for object_id, invalidation_blob in container_data:
                        cursor.execute(
                            "REPLACE INTO custom_dependencies VALUES (?, ?, ?, ?, ?)",
                            (
                                dependency.pipe_id,
                                dependency.configuration,
                                index,
                                object_id.to_bytes(),
                                bytes(invalidation_blob),
                            ),
                        )

            # Save objects
            for location, objects_set in objects.items():
                for object_id, content in objects_set.items():
                    data = bytes(content)
                    key = (
                        location.savepoint_id,
                        location.container_id,
                        location.configuration_id,
                        object_id.to_bytes(),
                    )
                    # Drop any chunks from a previous, larger version of this
                    # object; REPLACE on `objects` does not touch `object_chunks`
                    cursor.execute(DELETE_CHUNKS_FOR_KEY, key)
                    if len(data) <= CHUNK_SIZE:
                        cursor.execute(PUT_QUERY, (*key, object_id.serialize(), data))
                    else:
                        count = (len(data) + CHUNK_SIZE - 1) // CHUNK_SIZE
                        cursor.execute(
                            PUT_CHUNKED_QUERY,
                            (*key, object_id.serialize(), b"", count),
                        )
                        for index in range(count):
                            piece = data[index * CHUNK_SIZE : (index + 1) * CHUNK_SIZE]
                            cursor.execute(PUT_CHUNK_QUERY, (*key, index, piece))

            # Write metadata
            self._write_metadata(cursor, _MetadataUpdate.OBJECT_SAVE)

    def _invalidate(
        self, invalidation_list: ModelPathSet, additional_objects: list[ObjectsToInvalidate]
    ) -> InvalidatedObjects:
        if len(invalidation_list) == 0 and len(additional_objects) == 0:
            return {}

        object_id_type: type[ObjectID] = get_singleton(ObjectID)  # type: ignore[type-abstract]
        # Generate a random UUID, this will be needed to create a unique temporary table
        table_uuid = uuid4().hex
        # The result that will be returned by this function
        invalidated: InvalidatedObjects = defaultdict(set)
        with self._cursor() as cursor:
            # Create the required tables for invalidations, all prefixed with
            # UUID, these are:
            # * model_paths_{UUID}: input `model_paths`
            # * additional_objects_{UUID}: input `additional_objects`
            # * invalidated_objects_{UUID}: the list of rowids that have been
            #     invalidated. This is used internally by the queries.
            cursor.executescript(CREATE_TABLE_INVALIDATE.format(uuid=table_uuid))
            # Pour our input data into the temporary tables
            for path in invalidation_list:
                cursor.execute(f"REPLACE INTO model_paths_{table_uuid} VALUES (?)", (path,))
            for object_set in additional_objects:
                for object_ in object_set.objects:
                    cursor.execute(
                        f"REPLACE INTO additional_objects_{table_uuid} VALUES (?, ?, ?, ?, ?)",
                        (
                            object_set.savepoint_range.start,
                            object_set.savepoint_range.end,
                            object_set.container_id,
                            object_set.configuration_id,
                            object_.to_bytes(),
                        ),
                    )

            # Run the actual invalidation (see comment above the
            # `INVALIDATE_QUERY` for an explanation of how it selects the
            # objects to remove)
            cursor.executescript(
                INVALIDATE_QUERY.format(objectid_mask=_OBJECTID_MASK, uuid=table_uuid)
            )
            # Due to a limitation of sqlite3 only `execute` returns rows,
            # whereas executescript does not
            cursor.execute(INVALIDATE_QUERY_2.format(uuid=table_uuid))
            # Read the returned rows (the invalidated objects) and insert them
            # into the `invalidated` dictionary
            for row in cursor:
                object_id = row[0]
                location = ContainerLocation(
                    container_id=row[1],
                    savepoint_id=row[2],
                    configuration_id=row[3],
                )
                invalidated[location].add(object_id_type.from_bytes(object_id))

            # Remove chunks whose owning object was just invalidated
            cursor.execute(DELETE_ORPHAN_CHUNKS)
            # DROP the temporary tables as they are no longer needed
            cursor.execute(f"DROP TABLE additional_objects_{table_uuid};")
            cursor.execute(f"DROP TABLE model_paths_{table_uuid};")
            cursor.execute(f"DROP TABLE invalidated_objects_{table_uuid};")
            # Write the last_change field
            self._write_metadata(cursor, _MetadataUpdate.OBJECT_SAVE)
        return dict(invalidated)

    def _renumber_objects(self, stored: list[NodeDefinition], current: list[NodeDefinition]):
        """Leave the cache as running the current pipeline would have: keep the objects,
        dependencies and custom invalidation data of the nodes whose definition hash is unchanged,
        renumbered to the positions those nodes have now, and drop everything else. Objects guarded
        by a dependency range or custom invalidation data that cannot be carried over are dropped
        with it, since nothing would invalidate them any more.
        """

        def by_hash(nodes: list[NodeDefinition]) -> dict[str, NodeDefinition]:
            counts = Counter(n.definition_hash for n in nodes)
            return {n.definition_hash: n for n in nodes if counts[n.definition_hash] == 1}

        new = by_hash(current)
        matches = [(old, new[h]) for h, old in by_hash(stored).items() if h in new]
        savepoints = {o.range_start: n.range_start for o, n in matches if o.savepoint}
        pipes = {o.node_id: n.node_id for o, n in matches if not o.savepoint}
        targets: dict[tuple[int, int], set[tuple[int, int]]] = defaultdict(set)
        for o, n in matches:
            if not o.savepoint:
                targets[(o.range_start, o.range_end)].add((n.range_start, n.range_end))
        ranges = {old: next(iter(t)) for old, t in targets.items() if len(t) == 1}
        hits = Counter(ranges.values())
        ranges = {old: t for old, t in ranges.items() if hits[t] == 1}
        stored_pipes = {n.node_id: n for n in stored if not n.savepoint}

        with self._cursor() as cursor:
            cursor.execute(
                "SELECT DISTINCT savepoint_id_start, savepoint_id_end FROM dependency_keys"
            )
            lost_ranges = [r for r in map(tuple, cursor.fetchall()) if r not in ranges]
            cursor.execute("SELECT DISTINCT pipe_id FROM custom_dependencies")
            for (pipe_id,) in cursor.fetchall():
                if pipe_id in pipes:
                    continue
                # Data of a pipe the stored nodes do not know of could guard any object
                node = stored_pipes.get(pipe_id)
                lost_ranges.append((node.range_start, node.range_end) if node else (-1, 2**62))
            kept = {
                old: new_id
                for old, new_id in savepoints.items()
                if not any(start <= old <= end for start, end in lost_ranges)
            }
            pypeline_logger.debug_log(
                f"Pipeline changed: keeping savepoints {sorted(kept.items())},"
                f" pipes {sorted(pipes.items())}"
            )

            cursor.execute(
                "CREATE TEMPORARY TABLE savepoint_map(old INT PRIMARY KEY, new INT NOT NULL)"
            )
            cursor.executemany("INSERT INTO savepoint_map VALUES (?, ?)", kept.items())
            cursor.execute(
                "CREATE TEMPORARY TABLE range_map(old_start INT, old_end INT, new_start INT,"
                " new_end INT, PRIMARY KEY (old_start, old_end))"
            )
            cursor.executemany(
                "INSERT INTO range_map VALUES (?, ?, ?, ?)",
                [(*old, *new_range) for old, new_range in ranges.items()],
            )
            cursor.execute("CREATE TEMPORARY TABLE pipe_map(old INT PRIMARY KEY, new INT NOT NULL)")
            cursor.executemany("INSERT INTO pipe_map VALUES (?, ?)", pipes.items())

            for table in ("objects", "object_chunks"):
                cursor.execute(
                    f"DELETE FROM {table} WHERE savepoint_id NOT IN (SELECT old FROM savepoint_map)"
                )
            unmapped_keys = (
                "SELECT id FROM dependency_keys WHERE (savepoint_id_start, savepoint_id_end)"
                " NOT IN (SELECT old_start, old_end FROM range_map)"
            )
            cursor.execute(f"DELETE FROM dependencies WHERE key_id IN ({unmapped_keys})")
            cursor.execute(f"DELETE FROM dependency_keys WHERE id IN ({unmapped_keys})")
            cursor.execute(
                "DELETE FROM custom_dependencies WHERE pipe_id NOT IN (SELECT old FROM pipe_map)"
            )

            # Renumber in two steps through negative ids, so that no row takes an id still held by
            # another
            for table in ("objects", "object_chunks"):
                cursor.execute(
                    f"UPDATE {table} SET savepoint_id ="
                    " -1 - (SELECT new FROM savepoint_map WHERE old = savepoint_id)"
                    " WHERE savepoint_id IN (SELECT old FROM savepoint_map WHERE old != new)"
                )
                cursor.execute(
                    f"UPDATE {table} SET savepoint_id = -1 - savepoint_id WHERE savepoint_id < 0"
                )
            cursor.execute(
                "UPDATE dependency_keys SET (savepoint_id_start, savepoint_id_end) ="
                " (SELECT -1 - new_start, -1 - new_end FROM range_map"
                "  WHERE old_start = savepoint_id_start AND old_end = savepoint_id_end)"
                " WHERE (savepoint_id_start, savepoint_id_end) IN"
                " (SELECT old_start, old_end FROM range_map"
                "  WHERE (old_start, old_end) != (new_start, new_end))"
            )
            cursor.execute(
                "UPDATE dependency_keys SET savepoint_id_start = -1 - savepoint_id_start,"
                " savepoint_id_end = -1 - savepoint_id_end WHERE savepoint_id_start < 0"
            )
            cursor.execute(
                "UPDATE custom_dependencies"
                " SET pipe_id = -1 - (SELECT new FROM pipe_map WHERE old = pipe_id)"
                " WHERE pipe_id IN (SELECT old FROM pipe_map WHERE old != new)"
            )
            cursor.execute(
                "UPDATE custom_dependencies SET pipe_id = -1 - pipe_id WHERE pipe_id < 0"
            )

            for table in ("savepoint_map", "range_map", "pipe_map"):
                cursor.execute(f"DROP TABLE temp.{table}")
            self._write_metadata(cursor, _MetadataUpdate.OBJECT_SAVE)

    def prune_objects(self):
        with self._cursor() as cursor:
            cursor.execute("DELETE FROM objects")
            cursor.execute("DELETE FROM object_chunks")
            cursor.execute("DELETE FROM dependencies")
            cursor.execute("DELETE FROM dependency_keys")
            cursor.execute("DELETE FROM dependency_paths")
            cursor.execute("DELETE FROM custom_dependencies")
            self._write_metadata(cursor, _MetadataUpdate.OBJECT_SAVE)

    def get_epoch(self) -> int:
        return self.epoch

    def get_model(self) -> tuple[Model, int]:
        model, changed = self._model_type.deserialize(
            self._model_path.read_bytes(), str(self._model_path)
        )
        if changed:
            self.prune_objects()
            self._write_model(model)
        return (model, self.epoch)

    def unprocessed_model_changes(self) -> tuple[ModelDiff, bytes | None]:
        model_diff_type = get_singleton(ModelDiff)  # type: ignore[type-abstract]
        # Cheap gate: only run a full diff when the model file actually changed.
        with self._cursor() as cursor:
            cursor.execute(
                "SELECT model_hash, model_mtime, last_seen_model FROM project WHERE id is 0"
            )
            stored_hash, stored_mtime, last_seen_blob = cursor.fetchone()

        # No baseline yet (fresh project or freshly migrated DB): adopt the
        # current on-disk model as the baseline. This is the first time the
        # model is loaded, so the caches are still empty and there is nothing
        # to reconcile.
        if last_seen_blob is None:
            model_bytes = self._model_path.read_bytes()
            with self._cursor() as cursor:
                cursor.execute(
                    "UPDATE project SET model_hash = ?, model_mtime = ?, last_seen_model = ?"
                    " WHERE id is 0",
                    (
                        compute_hash(model_bytes),
                        self._model_path.stat().st_mtime,
                        _encode_model_copy(model_bytes),
                    ),
                )
            return model_diff_type(), None

        model_mtime = self._model_path.stat().st_mtime
        # WARNING: a content change that leaves the mtime untouched would be
        #   missed here.
        if stored_mtime == model_mtime:
            return model_diff_type(), None

        current_bytes = self._model_path.read_bytes()
        if compute_hash(current_bytes) == stored_hash:
            # Only the mtime moved, the content is unchanged: refresh the mtime
            # so we can skip hashing next time.
            with self._cursor() as cursor:
                cursor.execute("UPDATE project SET model_mtime = ? WHERE id is 0", (model_mtime,))
            return model_diff_type(), None

        # The content changed: diff the baseline against the current model and
        # return the raw bytes alongside it.
        last_seen, _ = self._model_type.deserialize(_decode_model_copy(bytes(last_seen_blob)))
        current_model, _ = self._model_type.deserialize(current_bytes)
        return last_seen.diff(current_model), current_bytes

    def set_model(
        self,
        new_model: Model,
        changed_paths: ModelPathSet,
        custom_invalidations: list[ObjectsToInvalidate],
        model_bytes: bytes | None = None,
    ) -> SetModelResult:
        invalidated = self._invalidate(changed_paths, custom_invalidations)
        # `model_bytes` is set when the change already happened on disk (a
        # hand-edited file): adopt those exact bytes so the edit is not rewritten
        # in canonical form. Otherwise serialize the model we were given.
        if model_bytes is None:
            model_bytes = new_model.serialize()
        self._write_model_bytes(model_bytes)
        self._send_local_invalidation(invalidated, self.epoch)
        return SetModelResult(self.epoch, invalidated)

    def _write_model(self, new_model: Model) -> int:
        return self._write_model_bytes(new_model.serialize())

    def _write_model_bytes(self, model_bytes: bytes) -> int:
        # Rewrite the file only when its content differs, so adopting bytes that
        # already match what is on disk leaves the file (and its formatting)
        # untouched.
        if self._model_path.read_bytes() != model_bytes:
            self._model_path.write_bytes(model_bytes)

        # Refresh the baseline (hash, mtime, last_seen) so that
        # unprocessed_model_changes() does not re-detect this same content.
        with self._cursor() as cursor:
            cursor.execute(
                "UPDATE project SET model_hash = ?, model_mtime = ?, last_seen_model = ?"
                " WHERE id is 0",
                (
                    compute_hash(model_bytes),
                    self._model_path.stat().st_mtime,
                    _encode_model_copy(model_bytes),
                ),
            )
            self.epoch += 1
            self._write_metadata(cursor, _MetadataUpdate.MODEL_SAVE)
            return self.epoch

    def metadata(self) -> ProjectMetadata:
        columns = ("version", "last_fetch", "last_object_save", "last_model_save")
        with self._cursor() as cursor:
            cursor.execute(f"SELECT {", ".join(columns)} FROM project WHERE id is 0")
            result = cursor.fetchone()

        return ProjectMetadata(
            version=result[0],
            pipeline_description_hash="",
            last_fetch=datetime.fromtimestamp(result[1], timezone.utc),
            last_object_save=datetime.fromtimestamp(result[2], timezone.utc),
            last_model_save=datetime.fromtimestamp(result[3], timezone.utc),
        )

    def _assert_no_overwrite(self, filename: str):
        """Checks that the filename will not overwrite a file in the model directory"""
        path = self._model_directory / filename
        if path.exists():
            raise ValueError(f"{path!s} already exists")

    def put_files_in_storage(self, files: list[FileStorageEntry]) -> list[str]:
        result = []
        for file in files:
            if not string_is_filename(file.name):
                raise ValueError(f"{file.name} is not a valid filename")

            if file.contents is not None:
                self._assert_no_overwrite(file.name)
                file_path = self._model_directory / file.name
                file_path.write_bytes(file.contents)
                hash_ = compute_hash(file.contents)

            elif file.path is not None:
                if file.path.parent.resolve() != self._model_directory:
                    # If here, the file is not in the directory where the model
                    # is present, copy it there
                    self._assert_no_overwrite(file.path.name)
                    file_path = self._model_directory / file.path.name
                    shutil.copy2(file.path, file_path)
                else:
                    file_path = file.path

                hash_ = compute_hash(file_path)

            self._write_link_file(file_path, hash_)
            result.append(hash_)

        return result

    def get_files_from_storage(self, requests: list[FileRequest]) -> dict[str, bytes]:
        return {r.hash: self._find_file(r).read_bytes() for r in requests}

    def _write_link_file(self, path: Path, hash_: str):
        link_file = self._cache_dir / f"resources/{hash_}.link"
        link_file.parent.mkdir(parents=True, exist_ok=True)

        data = {}
        if link_file.is_file():
            data = yaml.safe_load(link_file.read_text())

        paths = {Path(p) for p in data.get("PathHints", [])}
        paths.add(path.resolve())
        paths.add(path.relative_to(self._model_directory, walk_up=True))

        mtimes = [data.get("ModifiedTime", 0)]
        for path_element in paths:
            try:
                stat = path_element.stat()
            except (OSError, ValueError):
                continue

            mtimes.append(stat.st_mtime)

        data = {"PathHints": [str(p) for p in paths], "ModifiedTime": max(mtimes)}
        link_file.write_text(yaml.safe_dump(data))

    def _find_file(self, request: FileRequest) -> Path:
        link_file = self._cache_dir / f"resources/{request.hash}.link"
        if link_file.is_file():
            data = yaml.safe_load(link_file.read_text())

            # Read the `PathHints` list, normalize the entries to all absolute paths
            found_paths: list[Path] = []
            for path in data["PathHints"]:
                path_path = Path(path)
                if not path_path.is_absolute():
                    path_path = (self._model_directory / path_path).resolve()

                try:
                    if path_path.is_file():
                        found_paths.append(path_path)
                except OSError:
                    pypeline_logger.debug_log(f"Skipping missing path {path_path!s}")

            # Try and find a file from found_paths that matches the `ModifiedTime`
            mtime = data["ModifiedTime"]
            for path in found_paths:
                if path.stat().st_mtime == mtime:
                    return path

            # If here none of the found_paths matched mtime, try and update it
            for path in found_paths:
                if compute_hash(path) == request.hash:
                    data["ModifiedTime"] = path.stat().st_mtime
                    link_file.write_text(yaml.safe_dump(data))
                    return path

        # If here, none of the paths in found_paths had a matching hash
        # First check if there is a file in the model directory that matches
        if request.name is not None:
            maybe_file = self._model_directory / request.name
            if self._compare_file(maybe_file, request):
                self._write_link_file(maybe_file, request.hash)
                return maybe_file

        # If here, as a last resort, scan the entire model directory to try and
        # find the file
        with os.scandir(self._model_directory) as scan_iter:
            for entry in scan_iter:
                entry_path = Path(entry.path)
                if entry.is_file() and self._compare_file(entry_path, request):
                    self._write_link_file(entry_path, request.hash)
                    return entry_path

        # If here, no file has been found, throw an exception
        raise ValueError("Could not find a suitable file")

    @staticmethod
    def _compare_file(path: Path, request: FileRequest) -> bool:
        return (
            path.is_file()
            and (request.size is None or path.stat().st_size == request.size)
            and compute_hash(path) == request.hash
        )

    def get_custom_invalidation_data(
        self, pipe_id: int, configuration_hash: str
    ) -> PipeCustomInvalidation:
        with self._cursor() as cursor:
            cursor.execute(
                "SELECT argument_index, object_id, data FROM custom_dependencies"
                " WHERE pipe_id = ? AND configuration_hash = ?",
                (pipe_id, configuration_hash),
            )
            sql_result = cursor.fetchall()

        if len(sql_result) == 0:
            return []

        index_size = max(x[0] for x in sql_result)
        obj_id_type: type[ObjectID] = get_singleton(ObjectID)  # type: ignore[type-abstract]
        result: list[list[tuple[ObjectID, bytes]]] = [[] for _ in range(index_size + 1)]
        for argument_index, object_id, data in sql_result:
            result[argument_index].append((obj_id_type.from_bytes(object_id), data))

        return result
