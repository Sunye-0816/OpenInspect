// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "recorder.h"

#include <sqlite3.h>

#include <fstream>
#include <stdexcept>

#include "output_json.h"
#include "run_manager.h"
#include "station_log.h"
#include "time_text.h"

namespace oi::station {
namespace fs = std::filesystem;
namespace {
using namespace std::chrono;
using std::to_string;

struct Error : std::runtime_error {
    int code;
    Error() : std::runtime_error("invalid SQLite header"), code(SQLITE_NOTADB) {}
    explicit Error(sqlite3* db)
        : std::runtime_error(sqlite3_errmsg(db)), code(sqlite3_errcode(db)) {}
};

auto openDb(const fs::path& path, int flags) {
    sqlite3* raw = nullptr;
    int rc = sqlite3_open_v2(path.u8string().c_str(), &raw, flags, nullptr);
    std::shared_ptr<sqlite3> db(raw, sqlite3_close);
    if (rc != SQLITE_OK) throw Error(raw);
    sqlite3_busy_timeout(raw, 3000);
    return db;
}

void exec(sqlite3* db, const char* sql) {
    if (sqlite3_exec(db, sql, nullptr, nullptr, nullptr) != SQLITE_OK) throw Error(db);
}

struct Query {
    sqlite3* db;
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> stmt{nullptr, sqlite3_finalize};
    Query(sqlite3* d, const char* sql, std::initializer_list<std::string> args = {}) : db(d) {
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(db, sql, -1, &raw, nullptr) != SQLITE_OK) throw Error(db);
        stmt.reset(raw);
        int i = 0;
        for (auto& arg : args)
            if (sqlite3_bind_text(raw, ++i, arg.c_str(), -1, SQLITE_TRANSIENT) != SQLITE_OK)
                throw Error(db);
    }
    bool next() {
        int rc = sqlite3_step(stmt.get());
        if (rc != SQLITE_DONE && rc != SQLITE_ROW) throw Error(db);
        return rc == SQLITE_ROW;
    }
    std::string text(int i) {
        auto p = sqlite3_column_text(stmt.get(), i);
        return p ? reinterpret_cast<const char*>(p) : "";
    }
    std::int64_t num(int i = 0) { return sqlite3_column_int64(stmt.get(), i); }
};

auto scalar(sqlite3* db, const char* sql) {
    Query q(db, sql);
    if (!q.next()) throw Error(db);
    return q.num();
}

void initialize(sqlite3* db) {
    if (scalar(db, "PRAGMA user_version") > 1) throw std::runtime_error("newer records schema");
    {
        Query wal(db, "PRAGMA journal_mode=WAL");
        if (!wal.next() || wal.text(0) != "wal") throw std::runtime_error("WAL unavailable");
    }
    exec(db, R"(PRAGMA synchronous=NORMAL;
        BEGIN;
        CREATE TABLE IF NOT EXISTS records(
            id INTEGER PRIMARY KEY AUTOINCREMENT,time_ms INTEGER,station TEXT,seq INTEGER,
            outcome TEXT,summary TEXT,outputs TEXT,image TEXT,path TEXT,bytes INTEGER DEFAULT 0);
        CREATE INDEX IF NOT EXISTS station_id ON records(station,id);
        CREATE INDEX IF NOT EXISTS station_outcome ON records(station,outcome,id);
        CREATE INDEX IF NOT EXISTS outcome_id ON records(outcome,id);
        CREATE INDEX IF NOT EXISTS by_hour ON records(time_ms/3600000,id);
        CREATE INDEX IF NOT EXISTS by_day ON records(time_ms/86400000,id);
        CREATE INDEX IF NOT EXISTS by_time ON records(time_ms);
        CREATE INDEX IF NOT EXISTS by_cycle ON records(station,seq,id);
        CREATE INDEX IF NOT EXISTS by_path ON records(path) WHERE path IS NOT NULL;
        CREATE INDEX IF NOT EXISTS images ON records(time_ms,id) WHERE path IS NOT NULL;
        CREATE TABLE IF NOT EXISTS usage(bytes INTEGER);
        INSERT INTO usage SELECT 0 WHERE NOT EXISTS(SELECT 1 FROM usage);
        CREATE TRIGGER IF NOT EXISTS resize AFTER UPDATE OF bytes ON records
            BEGIN UPDATE usage SET bytes=bytes+new.bytes-old.bytes; END;
        CREATE TRIGGER IF NOT EXISTS discard AFTER DELETE ON records WHEN old.bytes>0
            BEGIN UPDATE usage SET bytes=bytes-old.bytes; END;
        PRAGMA user_version=1; COMMIT;)");
    // 任务 029 加的列。旧版本的程序不认识也照样能读写这个库，所以不提高 user_version。
    if (!scalar(db, "SELECT count(*) FROM pragma_table_info('records') WHERE name='part_id'"))
        exec(db, "ALTER TABLE records ADD COLUMN part_id TEXT");
    if (!scalar(db, "SELECT count(*) FROM pragma_table_info('records') WHERE name='images'"))
        exec(db, "ALTER TABLE records ADD COLUMN images TEXT");
    exec(db, "CREATE INDEX IF NOT EXISTS by_part ON records(part_id,id) WHERE part_id IS NOT NULL");
    scalar(db, "SELECT max(id) FROM records");
}

auto millis(Recorder::Time time) {
    return duration_cast<milliseconds>(time.time_since_epoch()).count();
}

// 每次至多清理 500 条。删除失败保留关联，下次定时清理重试。
// 只在取原图、重跑和清理时读取路径。损坏的关联不能退回到只用主图。
cli::SavedPart savedPart(const std::string& text) {
    cli::SavedPart result;
    auto rows = Json::parse(text, nullptr, false);
    if (!rows.is_array() || rows.size() < 2 || rows.size() > kMaxStationCameras) return {};
    for (const auto& row : rows) {
        if (!row.is_object() || !row.contains("input") || !row["input"].is_string() ||
            !row.contains("path") || !row["path"].is_string() || !row.contains("bytes") ||
            !row["bytes"].is_number_unsigned())
            return {};
        result.push_back({row["input"].get<std::string>(), row["path"].get<std::string>(),
                          row["bytes"].get<std::uintmax_t>()});
    }
    return result;
}

bool removePart(const std::string& primary, const std::string& text) {
    cli::SavedPart files;
    if (text.empty())
        files.push_back({"", primary, 0});
    else
        files = savedPart(text);
    if (files.empty() || files.front().path != primary) return false;
    for (auto& file : files) {
        const auto path = fs::u8path(file.path);
        if (!cli::isLiveSavedImageName(path.filename().u8string())) return false;
    }
    for (auto& file : files) {
        std::error_code ec;
        fs::remove(fs::u8path(file.path), ec);
        if (ec) {
            logError("[records] remove: " + ec.message());
            return false;
        }
    }
    return true;
}

enum class Prune { kRecords, kImages, kSize };
bool prune(sqlite3* db, Prune kind, std::int64_t bound, const RecordOptions& options) {
    bool records = kind == Prune::kRecords;
    bool age = kind != Prune::kSize;
    auto excess = age ? 0 : scalar(db, "SELECT bytes FROM usage") - bound;
    if (!age && excess <= 0) return false;
    // 记录和图片分别在时间索引、只含图片的部分索引上做范围查找。先固定候选集再删除。
    const std::string source = records ? "WHERE" : "INDEXED BY images WHERE path IS NOT NULL AND";
    auto sql = "WITH batch AS MATERIALIZED (SELECT id,path,bytes,time_ms,images FROM records " +
               source +
               " time_ms<? ORDER BY time_ms,id LIMIT 500) SELECT * FROM batch ORDER BY time_ms,id";
    exec(db, "BEGIN IMMEDIATE");
    Query q(db, sql.c_str());
    if (sqlite3_bind_int64(q.stmt.get(), 1, age ? bound : INT64_MAX) != SQLITE_OK) throw Error(db);
    int changed = 0;
    while ((age || excess > 0) && q.next()) {
        if (!q.text(1).empty() && !removePart(q.text(1), q.text(4))) continue;
        excess -= q.num(2);
        Query(db,
              records ? "DELETE FROM records WHERE id=?"
                      : "UPDATE records SET path=NULL,bytes=0,images=NULL WHERE id=?",
              {to_string(q.num())})
            .next();
        ++changed;
    }
    exec(db, "COMMIT");
    if (age && options.age_scan)
        options.age_scan(sqlite3_stmt_status(q.stmt.get(), SQLITE_STMTSTATUS_FULLSCAN_STEP, 0));
    return changed == 500;
}
}  // namespace

void RecordStore::ensureOpen(const std::string& dir) {
    if (available() || dir.empty()) return;
    db_.reset();
    try {
        auto path = fs::u8path(dir) / "records" / "records.db";
        fs::create_directories(path.parent_path());
        auto connect = [&] {
            db_ = openDb(path, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
            // 检查成功前禁止关闭连接时自动合并、删除坏库的 WAL 和 SHM。
            sqlite3_db_config(db_.get(), SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE, 1,
                              static_cast<int*>(nullptr));
            initialize(db_.get());
            sqlite3_db_config(db_.get(), SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE, 0,
                              static_cast<int*>(nullptr));
        };
        try {
            // 无效文件头直接隔离，避免 SQLite 打开时重建旧的共享内存索引。
            char magic[16];
            if (std::ifstream(path, std::ios::binary).read(magic, sizeof magic) &&
                std::string(magic, 16) != std::string("SQLite format 3", 16))
                throw Error();
            connect();
        } catch (const Error& e) {
            if (e.code != SQLITE_CORRUPT && e.code != SQLITE_NOTADB) throw;
            db_.reset();
            auto suffix =
                ".corrupt-" + std::to_string(system_clock::now().time_since_epoch().count());
            logError(std::string("[records] ") + e.what() + ", preserving database as " + suffix);
            for (auto ext : {"-wal", "-shm", ""}) {
                auto file = fs::u8path(path.u8string() + ext);
                if (fs::exists(file)) fs::rename(file, fs::u8path(file.u8string() + suffix));
            }
            connect();
        }
        ready_ = true;
    } catch (const std::exception& e) {
        db_.reset();
        logError(std::string("[records] unavailable: ") + e.what());
    }
}
namespace {
Json summary(Query& q) {
    auto row = Json::parse(q.text(1));
    // 先确认是对象，避免 operator[] 把损坏的 null 摘要变成只有 id 和 image 的记录。
    auto& fields = row.get_ref<Json::object_t&>();
    fields["id"] = q.num();
    fields.emplace("part_id", nullptr);  // 加工件编号以前的记录
    fields["image"] = q.text(3).empty() ? Json(nullptr) : Json::parse(q.text(2));
    if (fields["image"].is_null() && fields.count("images")) fields["images"] = nullptr;
    return row;
}
}  // namespace

Json RecordStore::find(const fs::path& path, std::int64_t id, std::string* file,
                       cli::SavedPart* files) {
    auto db = openDb(path, SQLITE_OPEN_READONLY);
    Query q(db.get(), file ? "SELECT id,summary,image,path,images FROM records WHERE id=?"
                           : "SELECT id,summary,image,path,outputs FROM records WHERE id=?");
    if (sqlite3_bind_int64(q.stmt.get(), 1, id) != SQLITE_OK) throw Error(db.get());
    if (!q.next()) return nullptr;
    auto row = summary(q);
    if (file) {
        *file = q.text(3);
        if (files) files->clear();
        if (row.contains("images") && !file->empty()) {
            auto part = savedPart(q.text(4));
            if (part.empty() || part.size() != row.at("images").size() ||
                part.front().path != *file)
                file->clear();
            for (auto& item : part) {
                std::error_code ec;
                if (!fs::is_regular_file(fs::symlink_status(fs::u8path(item.path), ec)))
                    file->clear();
            }
            if (files && !file->empty()) *files = std::move(part);
        }
    } else
        row["outputs"] = Json::parse(q.text(4));
    return row;
}

namespace {
Json readPage(sqlite3* db, const RecordFilter& f, bool by_time) {
    // 各分支按编号倒序，SQLite 归并。每个分支都按毫秒精确比较，不假设时间随编号递增。
    std::string sql;
    std::vector<std::string> args;
    auto bind = [&](const std::string& value) {
        args.push_back(value);
        return "?" + to_string(3 + args.size());
    };
    auto term = [&](const std::string& index, const std::string& filter) {
        if (!sql.empty()) sql += " UNION ALL ";
        sql += "SELECT id,summary,image,path FROM records " + index +
               " WHERE id<=?1 AND time_ms>=?2 AND time_ms<?3" + filter;
    };
    if (by_time || !f.part_id.empty() || f.stations.size() > 64) {
        std::string where;
        auto include = [&](const char* col, const auto& values) {
            if (values.empty()) return;
            where += std::string(" AND ") + col + " IN (";
            for (const auto& value : values) where += bind(value) + ",";
            where.back() = ')';
        };
        include("station", f.stations);
        include("outcome", f.outcomes);
        if (!f.part_id.empty()) {
            term("INDEXED BY by_part", " AND part_id=" + bind(f.part_id) + where);
        } else if (by_time) {
            const auto begin = f.from / 3600000;
            const auto end = (f.to - 1) / 3600000;
            // 长区间只在两端按小时找，避免为了跳过结束时刻之后的数据扫半天。
            // 与 SQLite 一样整数除法向零截断，跨纪元时第 0 天也只会选一次。
            for (auto h = begin; h <= end;) {
                auto day = h / 24;
                if (end - begin > 168 && day != begin / 24 && day != end / 24) {
                    term("INDEXED BY by_day", " AND time_ms/86400000=" + to_string(day) + where);
                    h = day < 0 ? day * 24 + 1 : (day + 1) * 24;
                } else {
                    term("INDEXED BY by_hour", " AND time_ms/3600000=" + to_string(h) + where);
                    ++h;
                }
            }
        } else
            term("NOT INDEXED", where);
    } else {
        auto add = [&](const std::string& station) {
            if (f.outcomes.empty())
                term(station.empty() ? "NOT INDEXED" : "INDEXED BY station_id", station);
            for (const auto& outcome : f.outcomes)
                term(station.empty() ? "INDEXED BY outcome_id" : "INDEXED BY station_outcome",
                     station + " AND outcome=" + bind(outcome));
        };
        if (f.stations.empty()) add("");
        for (const auto& station : f.stations) add(" AND station=" + bind(station));
    }
    sql += " ORDER BY id DESC";
    Query q(db, sql.c_str());
    auto* stmt = q.stmt.get();
    int i = 0;
    for (std::int64_t n : {f.before ? f.before - 1 : INT64_MAX, f.from, f.to})
        if (sqlite3_bind_int64(stmt, ++i, n) != SQLITE_OK) throw Error(db);
    for (const auto& value : args)
        if (sqlite3_bind_text(stmt, ++i, value.data(), static_cast<int>(value.size()),
                              SQLITE_TRANSIENT) != SQLITE_OK)
            throw Error(db);
    Json rows = Json::array();
    bool more = false;
    while (q.next()) {
        // 多读一条有效记录再停。坏数据不占名额，也不影响最后一页的 more。
        Json row;
        try {
            row = summary(q);
        } catch (const Json::exception&) {
            logError("[records] skipping invalid summary or image for record " +
                     to_string(q.num()));
            continue;
        }
        if (rows.size() == static_cast<std::size_t>(f.limit)) {
            more = true;
            break;
        }
        rows.push_back(std::move(row));
    }
    Json page;
    page["records"] = std::move(rows);
    page["more"] = more;
    return page;
}

Json filteredPage(sqlite3* db, const RecordFilter& f) {
    if (f.from >= f.to) return Json{{"records", Json::array()}, {"more", false}};
    // 一个工件编号只有几条记录，直接按编号的索引找。
    if (!f.part_id.empty()) return readPage(db, f, false);
    // 限制 UNION 分支总数在 SQLite 默认的 500 以内，含首尾不完整的天。
    const bool bounded = (f.to - 1) / 86400000 - f.from / 86400000 <= 366;
    if (!bounded) return readPage(db, f, false);
    if (f.stations.size() <= 64 && (!f.stations.empty() || !f.outcomes.empty())) {
        // 稀有条件优先沿工位、判定索引找。旧区间可能要跳过大量新件，
        // 用 SQLite 指令数限制尝试成本，超限时丢掉本次结果，从头按时间查。
        // 按判定取大批记录时，给稀有判定留足索引扫描时间，避免退回去扫整段历史。
        // 普通列表页和不筛判定的查询仍尽早转按时间查。
        const int budget = f.limit > 100 && !f.outcomes.empty() ? 200000 : 50000;
        sqlite3_progress_handler(db, budget, [](void*) { return 1; }, nullptr);
        Json page;
        try {
            page = readPage(db, f, false);
        } catch (const Error& e) {
            if (e.code != SQLITE_INTERRUPT) throw;
        }
        // 重跑还要在这个连接上按编号取图，不能把预算带到下一条语句。
        sqlite3_progress_handler(db, 0, nullptr, nullptr);
        if (!page.is_null()) return page;
    }
    return readPage(db, f, true);
}

// 指定编号时直接取元数据，不解析摘要，也不读取流程输出。
std::vector<ReplayInput> replayById(sqlite3* db, const std::set<std::int64_t>& ids,
                                    std::int64_t limit) {
    if (ids.empty()) return {};
    std::string sql =
        "SELECT id,station,outcome,path,image,images,CASE WHEN images IS NOT NULL THEN summary END "
        "FROM records WHERE id IN (";
    for (auto id : ids) sql += to_string(id) + ",";
    sql.back() = ')';
    sql += " ORDER BY id DESC LIMIT " + to_string(limit);
    Query q(db, sql.c_str());
    std::vector<ReplayInput> rows;
    while (q.next()) {
        ReplayInput item{q.num(), q.text(1), q.text(2), q.text(3),
                         Json::parse(q.text(4), nullptr, false)};
        if (!q.text(5).empty()) {
            item.files = savedPart(q.text(5));
            auto fields = Json::parse(q.text(6), nullptr, false);
            if (fields.contains("images")) item.images = fields["images"];
            if (item.files.empty() || item.files.size() != item.images.size()) item.path.clear();
        }
        rows.push_back(std::move(item));
    }
    return rows;
}
}  // namespace

Json RecordStore::list(const fs::path& path, const RecordFilter& f) {
    auto db = openDb(path, SQLITE_OPEN_READONLY);
    return filteredPage(db.get(), f);
}

std::vector<ReplayInput> RecordStore::selectReplay(const fs::path& path, const RecordFilter& f,
                                                   const std::set<std::int64_t>& ids) {
    auto db = openDb(path, SQLITE_OPEN_READONLY);
    if (!ids.empty()) return replayById(db.get(), ids, f.limit);

    // 两次查询共用只读快照，避免清理线程在中间删除记录或解除图片关联。
    exec(db.get(), "BEGIN");
    std::set<std::int64_t> selected;
    const auto page = filteredPage(db.get(), f);
    for (const auto& row : page.at("records")) selected.insert(row.at("id").get<std::int64_t>());
    auto rows = replayById(db.get(), selected, f.limit);
    exec(db.get(), "COMMIT");
    return rows;
}

std::int64_t RecordStore::lastId(const fs::path& path) {
    auto db = openDb(path, SQLITE_OPEN_READONLY);
    return scalar(db.get(), "SELECT max(id) FROM records");
}

RecordCursor::RecordCursor(const fs::path& path, std::string name, system_clock::time_point since)
    : db_(openDb(path, SQLITE_OPEN_READWRITE)), name_(std::move(name)) {
    // 同写记录的连接。默认每记一次位置都要等落盘，磁盘慢时一直占着写锁，记录就写不进去了。
    // 断电最多丢掉最后几次的位置，那几条会再处理一遍。
    exec(db_.get(), "PRAGMA synchronous=NORMAL");
    exec(db_.get(), "CREATE TABLE IF NOT EXISTS cursors(name TEXT PRIMARY KEY,id INTEGER)");
    std::int64_t start = 0;
    {
        Query saved(db_.get(), "SELECT id FROM cursors WHERE name=?", {name_});
        if (saved.next()) {
            position_ = saved.num();
            return;
        }
        // 还没有 since 以后的记录时从下一条开始；sqlite_sequence 是用过的最大编号，记录删光了也在。
        // 要一句查完：分成两句时，两句之间写进来的那条会被跳过去，永远不处理。
        Query first(db_.get(),
                    "SELECT coalesce("
                    "(SELECT min(id)-1 FROM records WHERE time_ms>=CAST(? AS INTEGER)),"
                    "(SELECT seq FROM sqlite_sequence WHERE name='records'),0)",
                    {to_string(millis(since))});
        if (first.next()) start = first.num();
    }
    // 读完了再写：读没结束就写，中间别的连接写过时会失败。
    advance(start);
}

std::int64_t RecordCursor::lastId() { return scalar(db_.get(), "SELECT max(id) FROM records"); }

bool RecordCursor::next(std::int64_t* id, Json* record) {
    Query q(db_.get(),
            "SELECT id,summary,image,path,outputs FROM records WHERE id>CAST(? AS INTEGER)"
            " ORDER BY id LIMIT 1",
            {to_string(position_)});
    if (!q.next()) return false;
    *id = q.num();
    try {
        *record = summary(q);
        (*record)["outputs"] = Json::parse(q.text(4));
    } catch (const Json::exception&) {
        *record = nullptr;
    }
    return true;
}

void RecordCursor::advance(std::int64_t id) {
    Query(db_.get(), "INSERT OR REPLACE INTO cursors VALUES(?,CAST(? AS INTEGER))",
          {name_, to_string(id)})
        .next();
    position_ = id;
}

Recorder::Recorder(RecordStore& store, const StationFile& config, RecordOptions options,
                   std::function<Time()> clock)
    : store_(store),
      config_(config),
      options_(std::move(options)),
      clock_(clock ? clock : system_clock::now),
      total_(config.stations.size()),
      interval_(total_) {
    if (store.available()) worker_ = std::thread([this] { loop(); });
}

void Recorder::stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
    }
    cv_.notify_one();
    if (worker_.joinable()) worker_.join();
}

std::vector<cli::SaveCounts> Recorder::counts(bool interval) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!interval) return total_;
    return std::exchange(interval_, std::vector<cli::SaveCounts>(total_.size()));
}

void Recorder::enqueue(std::size_t i, const cli::CycleResult& r, Time t, const std::string& path,
                       std::uintmax_t bytes, const cli::SavedPart& files) {
    std::lock_guard<std::mutex> lock(mutex_);
    // 留出存图队列所有在途图的写成、轮转两种通知的位置。
    auto extra = path.empty() ? 0 : 2 * (cli::LiveImageSaver::kDefaultMaxQueueSize + 1);
    if (!store_.available() && !path.empty()) return;
    if (!store_.available() || queue_.size() >= options_.capacity + extra) {
        ++total_[i].dropped;
        ++interval_[i].dropped;
        return;
    }
    queue_.push_back({i, t, r, path, bytes, files});
    for (auto& item : queue_.back().cycle.images) item.image.data.reset();
    queue_.back().cycle.image.data.reset();  // 只需尺寸，尽早归还相机缓冲区
    cv_.notify_one();
}

void Recorder::loop() {
    auto db = store_.db_.get();
    const auto& cfg = config_.records;
    auto limit =
        options_.image_max_bytes ? options_.image_max_bytes : cfg.image_max_gb * 1073741824LL;
    auto next = Time::min();
    std::deque<Job> batch;
    auto count = [&](const auto& jobs, auto field) {
        for (const auto& job : jobs)
            if (job.path.empty()) {
                ++(total_[job.index].*field);
                ++(interval_[job.index].*field);
            }
    };
    // 写锁被别的连接占着（推给 MES 时要记位置，磁盘慢就占得久）不是库坏了：接着等，不丢记录。
    // 要停了才放弃。
    const auto whenUnlocked = [&](const auto& work) {
        for (bool logged = false;; logged = true) {
            try {
                return work();
            } catch (const Error& e) {
                sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
                std::lock_guard<std::mutex> lock(mutex_);
                if (e.code != SQLITE_BUSY || stopping_) throw;
            }
            if (!logged) logError("[records] the database is locked, waiting");
        }
    };
    try {
        // 每次运行的序号从 1 重新开始，迟到的存图通知不能改上次的记录。
        auto floor = to_string(scalar(db, "SELECT max(id) FROM records"));
        for (;;) {
            auto now = clock_();
            bool more = false;
            if (now >= next) {
                auto expire = [&](Prune kind, int days) {
                    if (days == 0) return false;
                    return whenUnlocked(
                        [&] { return prune(db, kind, millis(now) - days * 86400000LL, options_); });
                };
                more = expire(Prune::kRecords, cfg.keep_days) ||
                       expire(Prune::kImages, cfg.image_keep_days);
                if (!more) next = now + minutes(3);
            }
            if (!more && limit) {
                more = whenUnlocked([&] { return prune(db, Prune::kSize, limit, options_); });
            }
            {
                std::unique_lock<std::mutex> lock(mutex_);
                if (!more)
                    cv_.wait_for(lock, seconds(1), [&] { return stopping_ || !queue_.empty(); });
                if (queue_.empty()) {
                    if (stopping_) break;  // 停机只排空队列，历史清理下次继续
                    continue;
                }
                batch.swap(queue_);
            }
            if (options_.before_write) options_.before_write();
            whenUnlocked([&] {
                exec(db, "BEGIN");
                for (auto& job : batch) {
                    auto& r = job.cycle;
                    if (job.path.empty()) {
                        Query(db,
                              "INSERT INTO records"
                              "(time_ms,station,seq,outcome,summary,outputs,image,part_id)"
                              " VALUES(?,?,?,?,?,?,?,nullif(?,''))",
                              {to_string(millis(job.time)), r.station_id, to_string(r.seq),
                               cycleOutcomeName(r.outcome), dumpJson(cycleFields(r, job.time)),
                               dumpJson(outputsToJson(r.outputs, r.output_inputs.get())),
                               dumpJson(imageSizeJson(r.image)), r.part_id})
                            .next();
                    } else if (r.seq) {
                        Json files = Json::array();
                        if (job.files.size() > 1)
                            for (auto& item : job.files)
                                files.push_back(
                                    {{"input", item.input},
                                     {"path", fs::absolute(fs::u8path(item.path)).u8string()},
                                     {"bytes", item.bytes}});
                        Query(db,
                              "UPDATE records SET path=?,bytes=?,images=nullif(?,'') WHERE "
                              "station=? AND seq=? AND id>?",
                              {fs::absolute(fs::u8path(job.path)).u8string(), to_string(job.bytes),
                               files.empty() ? "" : dumpJson(files), config_.stations[job.index].id,
                               to_string(r.seq), floor})
                            .next();
                    } else {
                        // 启动扫描按文件名排序，第一张未必是主相机。
                        auto unlink = [&](const std::string& name) {
                            Query(db,
                                  "UPDATE records SET path=NULL,bytes=0,images=NULL WHERE path=?",
                                  {fs::absolute(fs::u8path(name)).u8string()})
                                .next();
                        };
                        if (job.files.empty())
                            unlink(job.path);
                        else
                            for (auto& file : job.files) unlink(file.path);
                    }
                }
                exec(db, "COMMIT");
            });
            {
                std::lock_guard<std::mutex> lock(mutex_);
                count(batch, &cli::SaveCounts::saved);
            }
            batch.clear();
            if (options_.after_write) options_.after_write();
        }
    } catch (const std::exception& e) {
        sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
        logError(std::string("[records] unavailable: ") + e.what());
        std::lock_guard<std::mutex> lock(mutex_);
        store_.ready_ = false;
        count(batch, &cli::SaveCounts::dropped);
        count(queue_, &cli::SaveCounts::dropped);
        queue_.clear();
    }
}
}  // namespace oi::station
