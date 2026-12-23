#include "infra_bloom_filter_policy.hpp"
#include <rocksdb/db.h>
#include <rocksdb/options.h>
#include <rocksdb/table.h>
#include <table/block_based/filter_policy_internal.h>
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
    Require(encoded.size()>=36,"missing encoded header");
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
    db.reset(); Ok(DB::DestroyDB(path.string(),o),"DestroyDB");
}
}
int main() {
    try {
        TestPrivateBuilderReaderContract(); TestDbReopen();
        std::cout<<"infra_rocksdb_bloom_filter_tests: PASS\n"; return 0;
    } catch(const std::exception& e) {
        std::cerr<<"infra_rocksdb_bloom_filter_tests: FAIL: "<<e.what()<<'\n'; return 1;
    }
}
