# asset-import

Turns a game dump the user owns into a playable title, on the user's own PC: identify the dump by hash (`importer.h`), fetch the pinned game sources (`sources.h`), and run the title's build recipe into a local cache (`build.h`). Nothing is uploaded or shared. ADR 0001 and ADR 0009 have the rules, and the header of `build.h` has the cache layout.

## Rebuild from scratch (P2-23, issue #189)

An ordinary build returns the cached build when its key is unchanged. Two PCs can have equal build IDs and still different module bytes, so a player needs a way past the cache:

```cpp
BuildRequest request;            // dump, progress and cancelled as for an ordinary build
request.force_rebuild = true;
BuildError error;
auto outcome = cache.build(*recipe, request, error);  // nullopt: see error.code and error.message
```

Call it in a process that has not loaded the title's module. That process would be refused.

| `error.code` | Meaning | What to tell the player |
|---|---|---|
| `in_use` | A running program has the cached build open. | Close every running Mario Party Together, then try again. |
| `already_running` | Another build of this title is running. | Wait for it, then try again. |
| `cancelled` | `BuildRequest::cancelled` returned true. | Nothing. |
| `failed` | Anything else: a download, the compiler, the disk, a lock file that cannot be opened. | `error.message`. |

After every one of these the previous build is still there, and an ordinary build returns it.

**What is made again:** the extracted disc, every object file, the module and the files installed next to it. They go into an empty folder; if leftovers of an interrupted build cannot be deleted, the build stops instead of using them. The fetched sources are compared byte by byte with what a new checkout of the pinned commit would hold, and a source with a changed, missing or extra file is downloaded again. Without such a change no network is needed.

**What is not made again:** what comes with the app or the PC. That is the compiler, the Windows SDK and CRT, the app's own runtime sources, and prebuilt libraries such as Dawn. Folders given as an archive or an override are used as they are.

### Fetched sources and the player's git settings

Two players must get the same source bytes, whatever their own git settings are, because the build ID does not show a difference. `sources.cpp` (`pinned_settings`) therefore fixes what can change a checkout, for its own git calls only: line endings (CRLF on Windows, LF elsewhere, where the source leaves them to the platform), symbolic links, attributes files, filters such as Git LFS, hooks, templates and sparse checkouts. It also drops variables such as `GIT_DIR`, ignores `git replace`, and turns git's traces off. The player's git configuration is never changed, and the rest of it still applies, such as a proxy. Archives and overrides keep the bytes they have.

An ordinary build trusts a cached checkout that is at the pinned commit. Only a rebuild from scratch compares its bytes.

### A build in use

On Windows the module loader keeps the module's file open, and then its folder cannot be renamed. `find_file_in_use` (`in_use.h`) looks for such a file before anything is downloaded again, extracted or compiled. Pinned sources that are missing from the cache are fetched before that, because the build key needs them.

**The remaining gap:** another process can load the module after this check, while the rebuild runs. Then the last step cannot move the old build aside. It retries for about 4 s, fails with `in_use`, and deletes the new build. The old one stays, also for the process that loaded it, but the time spent compiling is lost. A process that tries to load the module between the two renames at the very end finds no module and has to try again.

If the rebuilding process dies between those two renames, the old build is left as `.old-<key>`. The next build call of that title puts it back, whatever it builds itself. A source checkout set aside as `.old-<commit>` is put back the same way, also offline.

If a folder in the cache is a link or a junction, only the link is replaced. Nothing in the folder it names is changed.

Linux has no such file lock, so nothing is refused there. Its rule comes with the Linux track (D-2).

## Tests

`asset_import_unit` (`asset-import/tests`) and `unit` (`tests/unit/test_build.cpp`, with a fake git). All data is synthetic. `mpt_asset_import_hold_file` is the second process that keeps a file open.
