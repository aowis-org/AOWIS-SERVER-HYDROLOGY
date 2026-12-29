# Storage places

An application that contains Hydrology can keep its storms in several folders,
for example on different drives. One of them is active: new storms are saved
there. The list of storms always has those of all places.

This is for applications on the user's own computer (AOWIS-SERVER-Standalone).
The HTTP server does not offer it: its clients must not choose folders on the
server. Set `ServiceConfig::storage_places` to turn it on. Without it there is
only `output_directory`, no file or field below appears, and the requests
answer 404. `/status` has the flag as `storage_places`.

## What a place is

`output_directory` is the first place. It is always in the list and cannot be
removed, because the list itself and other files of Hydrology are there. A
chosen folder is used as it is when it is empty or has storms already. In a
folder with other files Hydrology makes a folder `aowis-storms` of its own.

```text
<output_directory>/storage-places.json                     the list, and moves that are not finished
<output_directory>/remembered-storms/<place>/<storm>.json  storms of the other places, for when these are away
<place>/aowis-storage-place.json                           the id of the place
<place>/in-use.lock                                        one application at a time (not in the first place)
<place>/storms/  <place>/<job-id>/  <place>/elevation-cache/   as in SAVED_STORMS.md
```

Every place is complete in itself: a storm and its terrain are in the same one.
Terrain is therefore shared only between storms of one place, and a duplicate is
saved where its original is. Calculating again does not change the place either.

**A drive that is away.** A place counts only while its folder has the file with
its id, so an empty mount point is never written to. Its storms stay in the list
with the state `unavailable`; they cannot be edited, calculated, moved or deleted.
They come back with the drive, also under another path once that folder is added
again. If the active place is away, creating a storm fails with `Storage place not
available: <name>`; nothing is saved elsewhere instead. A calculation that loses its
drive fails, and the storm keeps its former result.

**Removing** a place takes it off the list and deletes nothing. Adding the folder
again brings its storms back. A storm that is in two places, because a folder was
copied, is shown once; the other copy is counted in `skipped_storms` and left alone.

## Moving

Storms move when somebody asks for it, never because another place becomes active.
Storms with the same terrain move together. One move runs at a time.

1. The free space of the new place is checked.
2. The files are copied into a hidden folder of the new place, written through to
   the drive, read again and compared (SHA-256). On the same file system they get
   a second name instead, which takes no time and no space.
3. One write of `storage-places.json` decides that the new place counts.
4. The originals are deleted once nobody reads them any more.

If the application stops before step 3, the storm is where it was, and the copy is
deleted on the next start; after it, the storm is in the new place, and the
original is deleted. The same happens later if one of the drives is away on that
start. A move that fails or is aborted leaves the current storms where they are;
those that were done before stay in the new place.

Results can be viewed and storms edited during a move. Calculating, duplicating and
deleting them has to wait, and nothing can be moved while it is calculated.

## Requests

| Request | Answer |
| --- | --- |
| `GET /v1/storage-places` | `{"places": [...]}`, after looking which are there |
| `POST /v1/storage-places` `{"directory", "name"?}` | 201, the place. The folder must exist |
| `PATCH /v1/storage-places/{id}` `{"name"?, "active": true?}` | the place |
| `DELETE /v1/storage-places/{id}` | takes it off the list; not the first or the active one |
| `POST /v1/storage-move` `{"to", "from"}` or `{"to", "storms": [ids]}` | 202, the move |
| `GET /v1/storage-move` | the running or the last move |
| `DELETE /v1/storage-move` | aborts it |

What the state of the places does not allow is answered with 409.

```json
{"id": "5d0e…", "name": "Big disk", "directory": "/mnt/big/aowis-storms",
 "home": false, "active": true, "available": true, "problem": "", "used_by": "",
 "free_bytes": 5.1e11, "total_bytes": 2e12, "bytes": 9.4e9,
 "elevation_cache_bytes": 0, "skipped_storms": 0,
 "storms": [{"id": "2f0c…", "name": "Summer", "bytes": 9.4e9, "moves_with": []}]}
```

`problem` is `missing`, `in_use` (by the computer `used_by`) or `not_writable`. `name`
is empty for the first place until it gets one. Bytes that cannot be read are `null`.

```json
{"state": "running", "stage": "copying", "from": "…", "to": "…", "storm": "Summer",
 "error": "", "storms_total": 3, "storms_moved": 1, "progress": 0.4, "remaining_seconds": 95}
```

`state` is `idle`, `running`, `completed`, `failed` or `canceled`; `stage` is `waiting`,
`copying`, `verifying` or `finishing`.

A storm has `storage_place` and `storage_place_name` in addition, and `"moving": true`
while it is on its way.

The C++ functions are `storagePlaces`, `addStoragePlace`, `changeStoragePlace`,
`removeStoragePlace`, `moveStorms`, `storageMove` and `cancelStorageMove`.
Regression test: `aowis-hydrology-storage-places`.
