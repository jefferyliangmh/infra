#include "infra_bloom_filter_policy.hpp"
#include "infra/codec/crc32c.hpp"
#include "infra/hash/xxh64.hpp"
#include <rocksdb/db.h>
#include <rocksdb/options.h>
#include <rocksdb/table.h>
#include <rocksdb/statistics.h>
#include <table/block_based/filter_policy_internal.h>
#include "util/crc32c.h"
#include "util/xxhash.h"
// RocksDB's vendored xxHash header exposes XXH64 as a macro alias. Keep its
// compiled symbol name but prevent the macro from rewriting infra::hash::XXH64.
#undef XXH64
#undef XXH_NAMESPACE
#include <array>
#include <algorithm>
#include <random>
#include <filesystem>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>

namespace {
using namespace ROCKSDB_NAMESPACE;
void Require(bool v, const std::string& message) {
    if (!v) throw std::runtime_error(message);
}
void Ok(const Status& s, const char* where) {
    if (!s.ok()) throw std::runtime_error(std::string(where)+": "+s.ToString());
}
void TestPrivateBuilderReaderContract() {
    InfraBloomFilterPolicy policy(9.9,0x8f3f73b5cf1c9adeULL);
    BlockBasedTableOptions opts;
    FilterBuildingContext ctx(opts);
    std::unique_ptr<FilterBitsBuilder> b(policy.GetBuilderWithContext(ctx));
    Require(bool(b),"no builder");
    constexpr int count=10000;
    for(int i=0;i<count;++i) { auto k="present-"+std::to_string(i); b->AddKey(Slice(k)); }
    Require(b->EstimateEntriesAdded()==count,"entry estimate mismatch");
    const auto space=b->CalculateSpace(count);
    Require(b->ApproximateNumEntries(space)>=count,"space estimate under-provisions");
    const auto fp=b->EstimatedFpRate(count,space);
    Require(fp>=0.0 && fp<=1.0,"bad false-positive estimate");
    std::unique_ptr<const char[]> storage;
    const Slice encoded=b->Finish(&storage);
    Require(encoded.size()>=40,"missing encoded header/checksum");
    std::unique_ptr<FilterBitsReader> r(policy.GetFilterBitsReader(encoded));
    for(int i=0;i<count;++i) {
        auto k="present-"+std::to_string(i);
        Require(r->MayMatch(Slice(k)),"Bloom false negative");
    }
    std::size_t fps=0;
    for(int i=0;i<20000;++i) {
        auto k="absent-"+std::to_string(i);
        fps+=r->MayMatch(Slice(k));
    }
    Require(fps<4000,"false-positive rate exceeds 20% sanity bound");

    const char corrupt_data[] = "not-an-infra-bloom-payload";
    std::unique_ptr<FilterBitsReader> fail_open(
        policy.GetFilterBitsReader(Slice(corrupt_data, sizeof(corrupt_data) - 1)));
    Require(fail_open->MayMatch(Slice("any-key")),
            "corrupt filter must fail open rather than create a false negative");
}
void TestDbReopen() {
    const auto path=std::filesystem::temp_directory_path()/"infra-p11-rocksdb-filter-db";
    std::error_code ec; std::filesystem::remove_all(path,ec);
    Options o; o.create_if_missing=true; o.compression=kNoCompression; o.write_buffer_size=1u<<20;
    BlockBasedTableOptions table;
    table.filter_policy=std::make_shared<const InfraBloomFilterPolicy>(9.9,0x123456789abcdef0ULL);
    o.table_factory.reset(NewBlockBasedTableFactory(table));
    std::unique_ptr<DB> db;
    Ok(DB::Open(o,path.string(),&db),"Open");
    constexpr int n=3000;
    for(int i=0;i<n;++i) {
        auto k="db-key-"+std::to_string(i), v="value-"+std::to_string(i);
        Ok(db->Put(WriteOptions(),k,v),"Put");
    }
    Ok(db->Flush(FlushOptions()),"Flush");
    db.reset();
    Ok(DB::Open(o,path.string(),&db),"Reopen");
    for(int i=0;i<n;++i) {
        auto k="db-key-"+std::to_string(i); std::string v;
        Ok(db->Get(ReadOptions(),k,&v),"Get existing");
        Require(v=="value-"+std::to_string(i),"reopened value mismatch");
    }
    for(int i=0;i<n;++i) {
        auto k="missing-"+std::to_string(i); std::string v;
        Require(db->Get(ReadOptions(),k,&v).IsNotFound(),"missing key not NotFound");
    }
    db.reset(); Ok(DestroyDB(path.string(),o),"DestroyDB");
}


void TestAddKeyAndAltDeDuplication() {
    InfraBloomFilterPolicy policy(9.9, 0x5566778899aabbccULL);
    BlockBasedTableOptions options;
    FilterBuildingContext context(options);
    std::unique_ptr<FilterBitsBuilder> builder(policy.GetBuilderWithContext(context));
    Require(static_cast<bool>(builder), "dedup test builder is null");

    builder->AddKey(Slice("k1"));
    Require(builder->EstimateEntriesAdded() == 1, "AddKey initial estimate");

    builder->AddKeyAndAlt(Slice("k2"), Slice("a2"));
    Require(builder->EstimateEntriesAdded() == 3, "AddKeyAndAlt first pair");

    builder->AddKeyAndAlt(Slice("k3"), Slice("a3"));
    Require(builder->EstimateEntriesAdded() == 5, "AddKeyAndAlt second pair");

    // RocksDB explicitly requires AddKey(k4) not to de-duplicate against a3,
    // the alternate from the previous AddKeyAndAlt call.
    builder->AddKey(Slice("a3"));
    Require(builder->EstimateEntriesAdded() == 6,
            "standalone AddKey must not de-duplicate against stale alternate");
    builder->AddKey(Slice("a3"));
    Require(builder->EstimateEntriesAdded() == 6,
            "standalone AddKey must de-duplicate against previous main key");

    // AddKeyAndAlt after AddKey uses the new main key, not the older pair state.
    builder->AddKeyAndAlt(Slice("a3"), Slice("k4"));
    Require(builder->EstimateEntriesAdded() == 7,
            "AddKeyAndAlt must de-duplicate against the immediately preceding main key");
    builder->AddKeyAndAlt(Slice("k4"), Slice("k4"));
    Require(builder->EstimateEntriesAdded() == 7,
            "identical key/alternate and previous alternate must be de-duplicated");
}

void TestCrc32cAgainstRocksDb() {
    std::mt19937_64 random(0x435243333243ULL);
    const std::array<std::size_t, 26> lengths{
        0,1,2,3,4,7,8,9,15,16,17,31,32,33,63,64,65,127,128,255,256,511,512,1024,4096,65537
    };
    for(const auto length:lengths) {
        std::vector<std::byte> storage(length+32);
        for(auto& b:storage) b=static_cast<std::byte>(random() & 0xffu);
        for(std::size_t offset=0;offset<16;++offset) {
            const infra::ByteView view{storage.data()+offset,length};
            const auto* data=reinterpret_cast<const char*>(view.data());
            const auto upstream=crc32c::Value(data,view.size());
            Require(infra::codec::CRC32C::Compute(view)==upstream,
                    "infra CRC32C differs from RocksDB crc32c::Value");
            Require(infra::codec::CRC32C::ComputeSoftware(view)==upstream,
                    "infra software CRC32C differs from RocksDB");
            std::uint32_t infra_crc=0, infra_software_crc=0, rocks_crc=0;
            std::size_t pos=0;
            while(pos<view.size()) {
                const std::size_t chunk=std::min<std::size_t>(
                    (pos%97)+1,view.size()-pos);
                const auto part=view.subspan(pos,chunk);
                infra_crc=infra::codec::CRC32C::Extend(infra_crc,part);
                infra_software_crc=infra::codec::CRC32C::ExtendSoftware(infra_software_crc,part);
                rocks_crc=crc32c::Extend(
                    rocks_crc,reinterpret_cast<const char*>(part.data()),part.size());
                pos+=chunk;
            }
            Require(infra_crc==upstream && infra_software_crc==upstream &&
                    rocks_crc==upstream,
                    "CRC32C incremental extension differs across implementations");
        }
    }
}

void TestXxh64AgainstRocksDb() {
    std::mt19937_64 random(0x5858483634ULL);
    const std::array<std::size_t, 25> lengths{
        0,1,2,3,4,7,8,9,15,16,17,31,32,33,63,64,65,127,128,255,256,1024,4096,8192,65537
    };
    const std::array<std::uint64_t,5> seeds{
        0ULL,1ULL,42ULL,0x123456789abcdef0ULL,0xffffffffffffffffULL
    };
    for(const auto length:lengths) {
        std::vector<std::byte> storage(length+32);
        for(auto& b:storage) b=static_cast<std::byte>(random() & 0xffu);
        for(std::size_t offset=0;offset<16;++offset) {
            const infra::ByteView view{storage.data()+offset,length};
            for(const auto seed:seeds) {
                const auto upstream=static_cast<std::uint64_t>(::ROCKSDB_XXH64(
                    view.data(),view.size(),seed));
                const auto infra_hash=infra::hash::XXH64::Compute(view,seed);
                Require(infra_hash==upstream,
                        "infra XXH64 differs from RocksDB's pinned xxHash implementation");
            }
        }
    }
}

}
int main() {
    try {
        TestPrivateBuilderReaderContract();
        TestAddKeyAndAltDeDuplication();
        TestDbReopen();
        TestCrc32cAgainstRocksDb();
        TestXxh64AgainstRocksDb();
        std::cout<<"infra_rocksdb_bloom_filter_tests: PASS\n"; return 0;
    } catch(const std::exception& e) {
        std::cerr<<"infra_rocksdb_bloom_filter_tests: FAIL: "<<e.what()<<'\n'; return 1;
    }
}
