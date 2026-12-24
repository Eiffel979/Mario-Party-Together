// aurora includes <sqlite3.h>. On Windows the game module uses the system's SQLite: header and import
// library from the Windows SDK, whose version is in build_id (ADR 0009, P2-21 amendment item 8).
#pragma once
#include <winsqlite/winsqlite3.h>
