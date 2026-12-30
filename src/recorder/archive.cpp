#include "recording.h"
#include "envelope.h"

#include <sqlite3.h>
#include <openssl/rand.h>
#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <deque>
#include <stdexcept>

namespace rm::recorder {
namespace {
using namespace crypto;
constexpr size_t blobLimit = 65536;
using Session = std::array<uint8_t,16>;
constexpr std::string_view columns[] = {
    "session","batch","index","group","status","utc_us","monotonic_us","span_us",
    "period_ms","missed","cpu_percent","memory_total_B","memory_available_B",
    "rx_B","tx_B","read_B","write_B","rx_Bps","tx_Bps","read_Bps","write_Bps"
};
constexpr size_t baseCount = std::size(columns);
constexpr size_t columnCount = baseCount + std::size(details);
constexpr uint64_t extended = uint64_t{1} << 63;
static_assert(11 + std::size(details) < 63);
// Eight metadata words, at most four basic fields and twelve detail fields.
// Leave room for encapsulation and authentication even at maxBatch.
constexpr size_t maxRowBytes = 8*(8+4+12);
static_assert(24 + maxBatch*maxRowBytes + 2048 <= blobLimit);

void check(bool ok) {
    if (!ok) throw std::runtime_error("invalid or inconsistent archive");
}
void sql(bool ok) {
    if (!ok) throw std::runtime_error("archive storage failed (check lock, integrity and free space)");
}

struct Statement {
    sqlite3_stmt* stmt = nullptr;
    Statement(sqlite3* db, const char* query) {
        sql(sqlite3_prepare_v2(db, query, -1, &stmt, nullptr) == SQLITE_OK);
    }
    Statement(const Statement&) = delete;
    ~Statement() { sqlite3_finalize(stmt); }
    void number(int i, int64_t v) { sql(sqlite3_bind_int64(stmt,i,v) == SQLITE_OK); }
    void bytes(int i, View b) {
        sql(sqlite3_bind_blob64(stmt,i,b.data(),b.size(),SQLITE_TRANSIENT) == SQLITE_OK);
    }
    bool row() {
        int rc = sqlite3_step(stmt);
        sql(rc == SQLITE_ROW || rc == SQLITE_DONE);
        return rc == SQLITE_ROW;
    }
    int64_t integer(int c) {
        check(sqlite3_column_type(stmt,c) == SQLITE_INTEGER);
        return sqlite3_column_int64(stmt,c);
    }
    View blob(int c) {
        check(sqlite3_column_type(stmt,c) == SQLITE_BLOB);
        auto p = static_cast<const uint8_t*>(sqlite3_column_blob(stmt,c));
        int n = sqlite3_column_bytes(stmt,c);
        check(p && n > 0 && n <= int(blobLimit));
        return {p,static_cast<size_t>(n)};
    }
};

struct Database {
    std::unique_ptr<sqlite3,decltype(&sqlite3_close_v2)> handle{nullptr,sqlite3_close_v2};
    sqlite3* db = nullptr;
    Path root;
    void exec(const char* query) {
        sql(sqlite3_exec(db,query,nullptr,nullptr,nullptr) == SQLITE_OK);
    }
    int64_t scalar(const char* query) {
        Statement s(db,query);
        check(s.row());
        return s.integer(0);
    }
    void checkFiles() const {
        checkVault(root);
        checkFile(root / "archive.db");
        for (auto name : {"archive.db-wal","archive.db-shm","archive.db-journal"}) {
            const auto path = root / name;
            if (std::filesystem::symlink_status(path).type() != std::filesystem::file_type::not_found)
                checkFile(path);
        }
    }
    Database(const Path& directory, bool write) : root(directory) {
        checkFiles();
#ifdef _WIN32
        prepareWalFiles(root);
#endif
        auto path = (root / "archive.db").u8string();
        int flags = SQLITE_OPEN_NOFOLLOW | SQLITE_OPEN_FULLMUTEX |
                    (write ? SQLITE_OPEN_READWRITE : SQLITE_OPEN_READONLY);
        int rc = sqlite3_open_v2(reinterpret_cast<const char*>(path.c_str()),&db,flags,nullptr);
        handle.reset(db);
        sql(rc == SQLITE_OK);
        for (int option : {SQLITE_DBCONFIG_DEFENSIVE,SQLITE_DBCONFIG_TRUSTED_SCHEMA,
                           SQLITE_DBCONFIG_ENABLE_TRIGGER,SQLITE_DBCONFIG_ENABLE_VIEW}) {
            int value = option == SQLITE_DBCONFIG_DEFENSIVE, actual = -1;
            sql(sqlite3_db_config(db,option,value,&actual) == SQLITE_OK && actual == value);
        }
        sqlite3_limit(db,SQLITE_LIMIT_LENGTH,128*1024);
        sqlite3_limit(db,SQLITE_LIMIT_ATTACHED,0);
        sql(sqlite3_busy_timeout(db,1500) == SQLITE_OK);
        exec("PRAGMA temp_store=MEMORY; PRAGMA cache_size=-512;");
        if (write) {
            Statement journal(db,"PRAGMA journal_mode=WAL");
            sql(journal.row());
            const auto* mode = sqlite3_column_text(journal.stmt,0);
            sql(mode && sqlite3_stricmp(reinterpret_cast<const char*>(mode),"wal") == 0);
            sql(!journal.row());
            exec("PRAGMA synchronous=FULL; PRAGMA wal_autocheckpoint=256;");
#ifdef __APPLE__
            exec("PRAGMA fullfsync=ON");
#endif
            sql(scalar("PRAGMA synchronous") == 2);
        } else exec("PRAGMA query_only=ON");
    }
};

struct Transaction {
    Database& db;
    bool active = true;
    explicit Transaction(Database& d, bool write) : db(d) {
        db.exec(write ? "BEGIN IMMEDIATE" : "BEGIN");
    }
    ~Transaction() { if (active) sqlite3_exec(db.db,"ROLLBACK",nullptr,nullptr,nullptr); }
    void commit() { db.exec("COMMIT"); active = false; }
};

void put(Bytes& out, uint64_t v) {
    for (int i=0; i<8; ++i) { out.push_back(static_cast<uint8_t>(v)); v >>= 8; }
}
uint64_t take(View& data) {
    check(data.size() >= 8);
    uint64_t v = 0;
    for (int i=7; i>=0; --i) v = (v<<8) | data[i];
    data = data.subspan(8);
    return v;
}

// A different associated context for every position. The signed head binds
// the entire history without a full signature on each observation.
struct Head {
    int64_t seq = 0;
    Digest digest{};
    std::string receipt() const { return std::to_string(seq) + ":" + hex(digest); }
    Bytes context(const Identity& id, bool signing) const {
        Bytes data{'R','M','1',static_cast<uint8_t>(signing ? 'S' : 'B')};
        data.insert(data.end(),id.pin.begin(),id.pin.end());
        put(data,seq);
        data.insert(data.end(),digest.begin(),digest.end());
        return data;
    }
    void advance(Bytes& context, View ciphertext) {
        check(seq < INT64_MAX);
        context.insert(context.end(),ciphertext.begin(),ciphertext.end());
        digest = hash(context);
        ++seq;
    }
    void save(Database& db, const Identity& id, const Signer& signer) const {
        auto msg = context(id,true);
        auto sig = signer.sign(msg);
        id.verify(msg,sig);
        Statement q(db.db,"INSERT OR REPLACE INTO head(id,seq,digest,signature) VALUES(1,?,?,?)");
        q.number(1,seq); q.bytes(2,digest); q.bytes(3,sig);
        sql(!q.row() && sqlite3_changes(db.db)==1);
    }
    void validate(Database& db, const Identity& id) const {
        Statement q(db.db,"SELECT id,seq,digest,signature FROM head");
        check(q.row() && q.integer(0)==1 && q.integer(1)==seq &&
              std::ranges::equal(q.blob(2),digest));
        id.verify(context(id,true),q.blob(3));
        check(!q.row());
    }
};

// Version 2 moves contiguous prefixes of the same signed chain into private
// files. The index contains only numbers, never paths supplied by a database.
struct Layout {
    Head boundary; // chain state immediately before the first SQLite batch
    uint64_t sealedBytes{}; // includes every 8-byte frame length
    uint64_t activeBytes{}; // ciphertext only, used for the rollover threshold
};
void addBytes(uint64_t& total, uint64_t count) {
    check(count <= UINT64_MAX-total);
    total += count;
}
Path segmentPath(const Path& root, int64_t first, int64_t token) {
    check(first>0 && token>=0);
    return root / ("segment-" + std::to_string(first) + "-" + std::to_string(token) + ".rms");
}

template<class Visit>
uint64_t readSegment(const Path& path, int64_t count, Visit visit) {
    Input input(path);
    Bytes ciphertext;
    uint64_t size=0;
    while (count-- > 0) {
        std::array<uint8_t,8> frame{};
        input.read(frame);
        View view(frame);
        const auto length=take(view);
        check(length>0 && length<=blobLimit);
        ciphertext.resize(static_cast<size_t>(length));
        input.read(ciphertext);
        visit(ciphertext);
        addBytes(size,frame.size()+length);
    }
    input.requireEnd();
    return size;
}

using BatchReader = std::function<void(int64_t,View,View)>;
Head scan(Database& db, const Identity& id, std::string_view checkpoint,
          Layout* layout=nullptr, const BatchReader& reader={}) {
    const auto format=db.scalar("PRAGMA user_version");
#ifdef _WIN32
    // The last connection can remove WAL files until this snapshot is held.
    db.checkFiles();
#endif
    check((format==1 || format==2) &&
          db.scalar("SELECT count(*) FROM sqlite_schema WHERE type IN ('trigger','view')")==0);
    Head head{0,id.pin};
    Layout state;
    bool found = checkpoint.empty() || checkpoint == head.receipt();
    auto consume=[&](View ciphertext) {
        check(head.seq<INT64_MAX);
        auto context=head.context(id,false);
        if (reader) reader(head.seq+1,context,ciphertext);
        head.advance(context,ciphertext);
        if (!found && checkpoint==head.receipt()) found=true;
    };
    if (format==2) {
        Statement index(db.db,"SELECT first_seq,last_seq,token FROM segments ORDER BY first_seq");
        while (index.row()) {
            const auto first=index.integer(0), last=index.integer(1);
            check(head.seq<INT64_MAX && first==head.seq+1 && last>=first);
            auto path=segmentPath(db.root,first,index.integer(2));
            addBytes(state.sealedBytes,readSegment(path,last-first+1,consume));
        }
        check(state.sealedBytes>0);
    }
    state.boundary=head;
    Statement rows(db.db,"SELECT seq,payload FROM batches ORDER BY seq");
    while (rows.row()) {
        check(head.seq < INT64_MAX && rows.integer(0)==head.seq+1);
        auto ciphertext=rows.blob(1);
        addBytes(state.activeBytes,ciphertext.size());
        consume(ciphertext);
    }
    head.validate(db,id);
    if (!found) throw std::runtime_error("saved checkpoint missing or does not match");
    if (layout) *layout=state;
    return head;
}

void checkBudget(Database& db, uint64_t sealedBytes, uint64_t limit) {
    if (!limit) return;
    const auto pages=db.scalar("PRAGMA page_count"), pageSize=db.scalar("PRAGMA page_size");
    check(pages>0 && pageSize>0);
    if (sealedBytes>limit || uint64_t(pages)>(limit-sealedBytes)/uint64_t(pageSize))
        throw std::runtime_error("archive size limit reached");
}

// The caller holds the write transaction. Publish and verify the complete
// ciphertext file before committing the index and removal of SQLite rows.
// A crash before COMMIT leaves the old chain intact. A random token permits
// the next attempt to proceed without trusting or deleting any orphan files.
void sealSegment(Database& db, const Identity& id, const Head& head, Layout& layout, uint64_t limit) {
    check(layout.boundary.seq<head.seq);
    const auto first=layout.boundary.seq+1;
    uint64_t random{};
    check(RAND_bytes(reinterpret_cast<uint8_t*>(&random),sizeof(random))==1);
    const auto token=static_cast<int64_t>(random & INT64_MAX);
    const auto path=segmentPath(db.root,first,token);
    Output output(path);
    auto write=[&](View bytes) {
        output.write({reinterpret_cast<const char*>(bytes.data()),bytes.size()});
    };
    uint64_t size=0;
    {
        Statement rows(db.db,"SELECT seq,payload FROM batches ORDER BY seq");
        Bytes length;
        int64_t seq=layout.boundary.seq;
        while (rows.row()) {
            check(seq<head.seq && rows.integer(0)==seq+1);
            ++seq;
            const auto ciphertext=rows.blob(1);
            length.clear();
            put(length,ciphertext.size());
            write(length);
            write(ciphertext);
            addBytes(size,length.size()+ciphertext.size());
        }
        check(seq==head.seq);
    }
    if (!layout.sealedBytes)
        db.exec("CREATE TABLE segments(first_seq INTEGER PRIMARY KEY,last_seq INTEGER NOT NULL,"
                "token INTEGER NOT NULL) STRICT; PRAGMA user_version=2;");
    Statement index(db.db,"INSERT INTO segments(first_seq,last_seq,token) VALUES(?,?,?)");
    index.number(1,first); index.number(2,head.seq); index.number(3,token);
    sql(!index.row() && sqlite3_changes(db.db)==1);
    db.exec("DELETE FROM batches");
    const auto count=head.seq-layout.boundary.seq;
    sql(sqlite3_changes64(db.db)==count);
    addBytes(layout.sealedBytes,size);
    checkBudget(db,layout.sealedBytes,limit);
    output.publish();
    auto replay=layout.boundary;
    const auto stored=readSegment(path,count,[&](View ciphertext) {
        auto context=replay.context(id,false);
        replay.advance(context,ciphertext);
    });
    check(stored==size && replay.seq==head.seq && replay.digest==head.digest);
    layout.boundary=head;
    layout.activeBytes=0;
}

struct Plain {
    Bytes bytes;
    ~Plain() { OPENSSL_cleanse(bytes.data(),bytes.size()); }
};

// Encrypted row (v1 when bit 63 is clear, extended otherwise): seven 64-bit metadata words, an availability mask,
// and the present 64-bit values in column order. No struct padding or locale.
void encode(Bytes& bytes, const Observation& row) {
    const auto& s = row.sample;
    check(static_cast<size_t>(s.group)<groups.size() && static_cast<size_t>(s.status)<states.size());
    check(s.span_us>=0 && row.periodMs>0);
    for (const auto& value : {s.cpu_percent,s.rx_bps,s.tx_bps,s.read_bps,s.write_bps})
        check(!value || (std::isfinite(*value) && *value>=0));
    check(!s.cpu_percent || *s.cpu_percent<=100);
    put(bytes,static_cast<uint64_t>(s.group)); put(bytes,static_cast<uint64_t>(s.status));
    put(bytes,s.utc_us); put(bytes,s.mono_us); put(bytes,s.span_us);
    put(bytes,row.periodMs); put(bytes,row.missed);
    uint64_t mask = 0;
    std::array<uint64_t,11> values{};
    size_t index = 0;
    auto field = [&](const auto& value) {
        if (value) {
            mask |= uint64_t{1}<<index;
            values[index] = std::bit_cast<uint64_t>(*value);
        }
        ++index;
    };
    field(s.cpu_percent); field(s.memory_total); field(s.memory_available);
    field(s.rx_bytes); field(s.tx_bytes); field(s.read_bytes); field(s.write_bytes);
    field(s.rx_bps); field(s.tx_bps); field(s.read_bps); field(s.write_bps);
    const auto& extra = s.extra;
    check(std::popcount(mask) <= 4 && std::popcount(extra.present) <= 12 &&
          (extra.present >> std::size(details)) == 0);
    if (extra.present) mask |= extended | (extra.present << 11);
    put(bytes,mask);
    for (size_t i=0;i<values.size();++i) if (mask & (1u<<i)) put(bytes,values[i]);
    for (size_t i=0;i<std::size(details);++i) {
        if (!((extra.present >> i) & 1)) continue;
        check(!details[i].group || *details[i].group == s.group);
        if (details[i].floating) {
            auto d = std::bit_cast<double>(extra.values[i]);
            check(std::isfinite(d) && d >= 0 && s.status == Status::Ok);
            if (s.group == Group::Cpu) check(d <= 100);
        }
        put(bytes,extra.values[i]);
    }
}

std::string decimal(double v) {
    check(std::isfinite(v));
    char chars[48];
    auto r = std::to_chars(chars,chars+sizeof(chars),v);
    check(r.ec == std::errc{});
    return {chars,r.ptr};
}

// This marker cannot be confused with a v1 totals batch count.
constexpr uint64_t historyMarker = 0x524d484953540001ULL;
constexpr size_t maxText=128;
using Preview = std::deque<HistoryRow>;
void remember(Preview& preview, size_t max, HistoryRow row) {
    if (preview.size()>=max) preview.pop_front();
    preview.push_back(std::move(row));
}

// OS labels are untrusted. Bound the encoding without splitting UTF-8 sequences,
// and replace invalid encodings and embedded control characters.
std::string clean(std::string_view in) {
    std::string out;
    for (size_t i=0;i<in.size() && out.size()<maxText;) {
        const auto c=static_cast<unsigned char>(in[i]);
        if (c<128) { out+=c<32 || c==127 ? '?' : char(c); ++i; continue; }
        size_t n=c<194 ? 0 : c<224 ? 2 : c<240 ? 3 : c<=244 ? 4 : 0;
        bool ok=n && i+n<=in.size();
        for (size_t j=1;ok && j<n;++j) ok=(in[i+j]&0xc0)==0x80;
        if (ok) {
            auto b=static_cast<unsigned char>(in[i+1]);
            ok=!(c==224 && b<160) && !(c==237 && b>=160) && !(c==240 && b<144) && !(c==244 && b>=144);
        }
        if (!ok) { out+='?'; ++i; continue; }
        if (out.size()+n>maxText) break;
        out.append(in.substr(i,n));
        i+=n;
    }
    return out;
}
void putText(Bytes& out, std::string_view value) {
    const auto text=clean(value);
    out.push_back(static_cast<uint8_t>(text.size()));
    out.insert(out.end(),text.begin(),text.end());
}
std::string takeText(View& in) {
    check(!in.empty());
    size_t n=in.front();
    check(n<=maxText && n<in.size());
    std::string value(reinterpret_cast<const char*>(in.data()+1),n);
    check(clean(value)==value);
    in=in.subspan(n+1);
    return value;
}
void encodeHistory(Bytes& bytes,const HistoryRow& r) {
    const size_t n=historyFields(r.type).size();
    check(r.utc>0 && r.pid>=0 && n<=r.values.size());
    put(bytes,static_cast<uint64_t>(r.type)); put(bytes,r.utc); put(bytes,r.mono);
    put(bytes,r.pid); put(bytes,r.start);
    for (const auto* s:{&r.name,&r.source,&r.status,&r.local,&r.remote}) putText(bytes,*s);
    uint64_t mask=0;
    for (size_t i=0;i<n;++i) {
        check(std::isfinite(r.values[i]));
        if (r.values[i]>=0) mask|=uint64_t{1}<<i;
    }
    put(bytes,mask);
    for (size_t i=0;i<n;++i) if (mask&(1u<<i)) put(bytes,std::bit_cast<uint64_t>(r.values[i]));
}
HistoryRow takeHistory(View& bytes) {
    HistoryRow r;
    auto kind=take(bytes);
    check(kind<historyNames.size());
    r.type=static_cast<HistoryType>(kind);
    r.utc=std::bit_cast<int64_t>(take(bytes)); r.mono=std::bit_cast<int64_t>(take(bytes));
    auto pid=take(bytes);
    check(pid<=INT32_MAX && r.utc>0);
    r.pid=static_cast<int>(pid); r.start=take(bytes);
    for (auto* s:{&r.name,&r.source,&r.status,&r.local,&r.remote}) *s=takeText(bytes);
    const auto mask=take(bytes);
    const auto n=historyFields(r.type).size();
    check(!(mask>>n));
    for (size_t i=0;i<n;++i) if (mask&(1u<<i)) {
        r.values[i]=std::bit_cast<double>(take(bytes));
        check(std::isfinite(r.values[i]) && r.values[i]>=0);
    }
    return r;
}
std::string quote(std::string_view s,bool json) {
    std::string out="\"";
    if (!json) {
        auto first=s.find_first_not_of(' ');
        if (first!=s.npos && std::string_view("=+-@").find(s[first])!=s.npos) out+="'";
    }
    for (auto c:s) {
        if (json && (c=='"' || c=='\\')) out+='\\';
        if (!json && c=='"') out+='"';
        out+=c;
    }
    return out+'"';
}
constexpr std::string_view commonFields[]={"session","batch","index","utc_us","monotonic_us",
    "pid","start_token","name","source","status","local_address","remote_address"};
void outputHistory(const HistoryRow& r,const std::string& session,int64_t seq,uint64_t index,
                   bool json, Output& file) {
    std::string line;
    if (json) line+='{';
    auto field=[&](std::string_view key,const std::string& v) {
        if (!line.empty() && line.back()!='{') line+=',';
        if (json) { line+='"'; line+=key; line+="\":"; }
        if (v.empty() && json) line+="null"; else line+=v;
    };
    field("session",quote(session,json)); field("batch",std::to_string(seq)); field("index",std::to_string(index));
    field("utc_us",std::to_string(r.utc)); field("monotonic_us",std::to_string(r.mono));
    field("pid",r.pid ? std::to_string(r.pid) : "");
    field("start_token",r.start ? quote(std::to_string(r.start),json) : "");
    size_t k=7;
    for (auto* text:{&r.name,&r.source,&r.status,&r.local,&r.remote})
        field(commonFields[k++],text->empty() ? "" : quote(*text,json));
    size_t i=0;
    for (auto name:historyFields(r.type)) {
        double value=r.values[i++];
        field(name,value>=0 ? decimal(value) : "");
    }
    if (json) line+='}';
    line+='\n';
    file.write(line);
}

void outputRows(View bytes, int64_t seq, const Selection& select, Output* file, Result& result,
                Preview* preview=nullptr, size_t limit=0) {
    check(bytes.size() >= 16);
    const auto session = hex(bytes.first(16));
    bytes = bytes.subspan(16);
    const auto count = take(bytes);
    if (count==historyMarker) {
        auto n=take(bytes);
        check(n && n<=maxBatch);
        for (uint64_t i=0;i<n;++i) {
            auto row=takeHistory(bytes);
            if (preview) remember(*preview,limit,std::move(row));
            else if (select.history==row.type && row.utc>=select.from && row.utc<select.until) {
                outputHistory(row,session,seq,i,select.json,*file);
                ++result.rows;
                if (row.type==HistoryType::Timeline && row.values[14]>=0 && row.values[14]<1e15)
                    result.missed+=static_cast<uint64_t>(row.values[14]);
            }
        }
        check(bytes.empty());
        return;
    }
    check(count && count <= maxBatch);
    for (uint64_t i=0;i<count;++i) {
        auto group = take(bytes), status = take(bytes);
        check(group < groups.size() && status < states.size());
        const int64_t utc = std::bit_cast<int64_t>(take(bytes));
        const auto mono = std::bit_cast<int64_t>(take(bytes));
        auto span = take(bytes), period = take(bytes), missed = take(bytes), mask = take(bytes);
        const bool expanded = mask & extended;
        mask &= ~extended;
        check(expanded ? (mask >> 11) && !(mask >> (11+std::size(details))) : !(mask >> 11));
        std::array<std::string,columnCount> fields{session,std::to_string(seq),std::to_string(i),
            std::string(groups[group]),std::string(states[status]),std::to_string(utc),
            std::to_string(mono),std::to_string(span),std::to_string(period),std::to_string(missed)};
        for (size_t f=0;f<11;++f) {
            if (!(mask & (1u<<f))) continue;
            auto v = take(bytes);
            fields[10+f] = f==0 || f>=7 ? decimal(std::bit_cast<double>(v)) : std::to_string(v);
        }
        for (size_t f=0;f<std::size(details);++f) {
            if (!((mask >> (11+f)) & 1)) continue;
            check(!details[f].group || static_cast<size_t>(*details[f].group)==group);
            auto v = take(bytes);
            fields[baseCount+f] = details[f].floating ? decimal(std::bit_cast<double>(v)) : std::to_string(v);
        }
        if (preview) {
            HistoryRow r;
            r.utc=utc; r.mono=mono;
            r.source=groups[group]; r.status=states[status];
            auto number=[&](size_t f) {
                double value=-1;
                if (!fields[f].empty()) {
                    auto end=fields[f].data()+fields[f].size();
                    auto parsed=std::from_chars(fields[f].data(),end,value);
                    check(parsed.ec==std::errc{} && parsed.ptr==end);
                }
                return value;
            };
            r.values[0]=number(10);
            if (number(11)>0 && number(12)>=0) r.values[1]=100*(1-number(12)/number(11));
            r.values[3]=number(18); r.values[4]=number(17);
            r.values[5]=number(19); r.values[6]=number(20);
            remember(*preview,limit,std::move(r));
            continue;
        }
        if (select.history || !select.enabled[group] || utc < select.from || utc >= select.until) continue;
        std::string line;
        if (select.json) line += '{';
        for (size_t j=0;j<(select.basicColumns ? baseCount : columnCount);++j) {
            if (j) line += ',';
            if (select.json) {
                line += '"'; line += j<baseCount ? columns[j] : details[j-baseCount].name; line += "\":";
                if (fields[j].empty()) { line += "null"; continue; }
                // Raw byte counters are strings to preserve all 64 bits in JS.
                if (j==0 || j==3 || j==4 || (j>=11 && j<=16) ||
                    (j>=baseCount && !details[j-baseCount].floating)) {
                    line += '"'; line += fields[j]; line += '"'; continue;
                }
            }
            line += fields[j];
        }
        if (select.json) line += '}';
        line += '\n';
        file->write(line);
        ++result.rows;
        result.missed += missed;
    }
    check(bytes.empty());
}
} // namespace

std::string initialize(const Path& root, std::string_view password) {
    auto pin = crypto::enroll(root,password);
    Identity id(root,pin);
    Signer signer(root);
    saveFile(root / "archive.db",{});
#ifdef _WIN32
    // SQLite briefly uses a rollback journal while switching to WAL.
    saveFile(root / "archive.db-journal",{});
#endif
    Database db(root,true);
    Transaction txn(db,true);
    db.exec("CREATE TABLE batches(seq INTEGER PRIMARY KEY,payload BLOB NOT NULL) STRICT;"
            "CREATE TABLE head(id INTEGER PRIMARY KEY CHECK(id=1),seq INTEGER NOT NULL,"
            "digest BLOB NOT NULL,signature BLOB NOT NULL) STRICT;"
            "PRAGMA user_version=1;");
#ifdef _WIN32
    db.checkFiles();
#endif
    Head{0,id.pin}.save(db,id,signer);
    txn.commit();
    return pin;
}

struct Writer::State {
    Identity id;
    WriterLock lock;
    Signer signer;
    Database db;
    Session session{};
    Head head;
    Layout layout;
    int64_t version{};
    uint64_t limit,rotateBytes;
    State(const Vault& v, uint64_t maxBytes)
        : id(v.path,v.pin), lock(v.path), signer(v.path), db(v.path,true),
          limit(maxBytes),rotateBytes(v.rotateBytes) {
        Transaction txn(db,true);
        version = db.scalar("PRAGMA data_version");
        head = scan(db,id,v.checkpoint,&layout);
        auto msg = head.context(id,true);
        id.verify(msg,signer.sign(msg));
        check(RAND_bytes(session.data(),session.size()));
        txn.commit();
    }
};

Writer::Writer(const Vault& v, uint64_t maxBytes) : state_(std::make_unique<State>(v,maxBytes)) {}
Writer::~Writer() = default;
std::string Writer::receipt() const { return state_->head.receipt(); }
bool Writer::shouldStop() const { return state_->lock.shouldStop(); }

void Writer::append(std::span<const Observation> rows) {
    check(!rows.empty() && rows.size() <= maxBatch);
    auto& s = *state_;
    Plain plain;
    plain.bytes.reserve(24 + rows.size()*maxRowBytes);
    plain.bytes.insert(plain.bytes.end(),s.session.begin(),s.session.end());
    put(plain.bytes,rows.size());
    for (const auto& row : rows) encode(plain.bytes,row);
    commit(plain.bytes);
}

void Writer::appendHistory(std::span<const HistoryRow> rows, std::atomic<uint64_t>* committed) {
    check(!rows.empty());
    // Keep the existing envelope allowance and decoder row limit. A short
    // label should not cost the same as five fully populated 128-byte fields.
    constexpr size_t payloadLimit = blobLimit - 2048;
    while (!rows.empty()) {
        size_t capacity = 32; // session, history marker and count
        size_t n = 0;
        for (const auto& row : rows.first(std::min(maxBatch, rows.size()))) {
            // clean() replaces invalid bytes one for one or truncates. Allow
            // all numeric values, even those omitted by the presence mask.
            size_t bound = 8 * (6 + row.values.size());
            for (const auto* text : {&row.name, &row.source, &row.status, &row.local, &row.remote})
                bound += 1 + std::min(maxText, text->size());
            if (capacity + bound > payloadLimit) break;
            capacity += bound;
            ++n;
        }
        check(n > 0);
        Plain plain;
        plain.bytes.reserve(capacity);
        plain.bytes.insert(plain.bytes.end(),state_->session.begin(),state_->session.end());
        put(plain.bytes,historyMarker); put(plain.bytes,n);
        for (const auto& row:rows.first(n)) encodeHistory(plain.bytes,row);
        check(plain.bytes.size() <= capacity);
        commit(plain.bytes);
        if (committed) *committed+=n;
        rows=rows.subspan(n);
    }
}

void Writer::commit(std::span<const uint8_t> plaintext) {
    auto& s=*state_;
    s.db.checkFiles();
    s.id.checkPin(s.db.root);
    auto context = s.head.context(s.id,false);
    Bytes ciphertext = s.id.seal(context,plaintext);
    check(ciphertext.size() <= blobLimit);
    Head next = s.head;
    next.advance(context,ciphertext);

    Transaction txn(s.db,true);
#ifndef _WIN32
    int moved = 1;
    sql(sqlite3_file_control(s.db.db,"main",SQLITE_FCNTL_HAS_MOVED,&moved)==SQLITE_OK && !moved);
#endif
    check(s.version == s.db.scalar("PRAGMA data_version"));
    s.head.validate(s.db,s.id);
    Statement insert(s.db.db,"INSERT INTO batches(seq,payload) VALUES(?,?)");
    insert.number(1,next.seq); insert.bytes(2,ciphertext);
    sql(!insert.row() && sqlite3_changes(s.db.db)==1);
    next.save(s.db,s.id,s.signer);
    auto layout=s.layout;
    addBytes(layout.activeBytes,ciphertext.size());
    if (s.rotateBytes && layout.activeBytes>=s.rotateBytes)
        sealSegment(s.db,s.id,next,layout,s.limit);
    else
        checkBudget(s.db,layout.sealedBytes,s.limit);
    txn.commit();
    s.head = next;
    s.layout=layout;
}

std::string verify(const Vault& v) {
    Identity id(v.path,v.pin);
    Database db(v.path,false);
    Transaction snapshot(db,false);
    return scan(db,id,v.checkpoint).receipt();
}

void requestStop(const Vault& v) {
    Identity id(v.path,v.pin);
    WriterLock::requestStop(v.path);
}

Result exportArchive(const Vault& v, std::string_view password, const Path& output, const Selection& sel) {
    if (sel.from >= sel.until || !std::ranges::any_of(sel.enabled,[](bool b){ return b; }))
        throw std::invalid_argument("invalid export selection");
    const auto target = checkedDestination(output);
    if (std::filesystem::symlink_status(target).type()!=std::filesystem::file_type::not_found)
        throw std::invalid_argument("export destination already exists");
    auto parent = target.parent_path();
    for (;;) {
        if (std::filesystem::equivalent(parent,v.path))
            throw std::invalid_argument("use an export destination outside the vault");
        if (parent == parent.parent_path()) break;
        parent = parent.parent_path();
    }
    Identity id(v.path,v.pin);
    auto key = id.unlock(v.path,password);
    Database db(v.path,false);
    Transaction snapshot(db,false);
    auto verified = scan(db,id,v.checkpoint);
    Output file(target);
    if (!sel.json && sel.history) {
        std::string header;
        for (auto col:commonFields) { if (!header.empty()) header+=','; header+=col; }
        for (auto col:historyFields(*sel.history)) { header+=','; header+=col; }
        file.write(header+"\n");
    } else if (!sel.json) {
        std::string header;
        for (auto col : columns) {
            if (!header.empty()) header += ',';
            header += col;
        }
        if (!sel.basicColumns) for (const auto& field : details) {
            header += ',';
            header += field.name;
        }
        file.write(header+"\n");
    }
    Result result{};
    auto current=scan(db,id,{},nullptr,[&](int64_t seq, View context, View ciphertext) {
        Plain plain;
        crypto::open(key.get(),context,ciphertext,plain.bytes);
        outputRows(plain.bytes,seq,sel,&file,result);
    });
    check(current.receipt() == verified.receipt());
    snapshot.commit();
    result.receipt = current.receipt();
    file.publish();
    return result;
}
std::vector<HistoryRow> recentHistory(const Vault& v, std::string_view password,size_t limit) {
    if (!limit || limit>65536) throw std::invalid_argument("invalid preview size");
    Identity id(v.path,v.pin);
    auto key=id.unlock(v.path,password);
    Database db(v.path,false);
    Transaction txn(db,false);
    auto head=scan(db,id,v.checkpoint);
    // The complete snapshot is authenticated before any row reaches the caller.
    Preview preview;
    Result result;
    auto current=scan(db,id,{},nullptr,[&](int64_t seq, View context, View ciphertext) {
        Plain plain;
        crypto::open(key.get(),context,ciphertext,plain.bytes);
        outputRows(plain.bytes,seq,{},nullptr,result,&preview,limit);
    });
    check(current.receipt()==head.receipt());
    txn.commit();
    return {std::make_move_iterator(preview.begin()),std::make_move_iterator(preview.end())};
}
} // namespace rm::recorder
