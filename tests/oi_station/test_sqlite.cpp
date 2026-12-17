// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0

#include <sqlite3.h>

#include <filesystem>
#include <iostream>
#include <memory>
#include <random>
#include <string>

namespace fs = std::filesystem;

int main() {
    const auto dir = fs::temp_directory_path() /
                     fs::u8path("运行记录_" + std::to_string(std::random_device{}()));
    if (!fs::create_directory(dir)) return 1;
    const auto path = dir / "records.db";
    sqlite3* raw = nullptr;
    const int rc = sqlite3_open_v2(path.u8string().c_str(), &raw,
                                   SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
    std::string result;
    auto collect = [](void* data, int, char** values, char**) {
        *static_cast<std::string*>(data) += values[0];
        return 0;
    };
    const char* sql =
        "PRAGMA journal_mode=WAL; CREATE TABLE records(station TEXT);"
        "INSERT INTO records VALUES('工位'); SELECT station FROM records;";
    const bool ok =
        rc == SQLITE_OK && sqlite3_exec(raw, sql, collect, &result, nullptr) == SQLITE_OK &&
        result == "wal工位" && fs::exists(path) && sqlite3_libversion_number() == 3055000 &&
        sqlite3_threadsafe() == 1 && sqlite3_compileoption_used("OMIT_LOAD_EXTENSION") &&
        sqlite3_compileoption_used("DQS=0");
    if (!ok) std::cerr << sqlite3_errmsg(raw) << " (" << result << ")\n";
    db.reset();
    fs::remove_all(dir);
    return ok ? 0 : 1;
}
