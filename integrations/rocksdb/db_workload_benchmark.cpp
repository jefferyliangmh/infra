#include "infra_bloom_filter_policy.hpp"

#include <rocksdb/db.h>
#include <rocksdb/options.h>
#include <rocksdb/statistics.h>
#include <rocksdb/table.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using namespace ROCKSDB_NAMESPACE;
using Clock=std::chrono::steady_clock;

struct Result {
    double write_flush_ms{};
    double hit_read_ms{};
    double miss_read_ms{};
    std::uint64_t sst_bytes{};
    std::uint64_t bloom_useful{};
    std::uint64_t bloom_full_positive{};
    std::uint64_t bloom_true_positive{};
    std::uint64_t bloom_false_positive{};
    std::uint64_t bloom_checks{};
    double observed_fp_rate{-1.0};
};

void Require(bool condition,const std::string& message) {
    if(!condition) throw std::runtime_error(message);
}

template<class F>
double Milliseconds(F&& function) {
    const auto start=Clock::now();
    function();
    return std::chrono::duration<double,std::milli>(Clock::now()-start).count();
}

Result RunPolicy(const std::string& policy_name,
                 std::shared_ptr<const FilterPolicy> policy,
                 std::size_t round,
                 const std::vector<std::string>& keys,
                 const std::string& value,
                 std::size_t query_count) {
    const auto path=std::filesystem::temp_directory_path()/
        ("infra-p11-rocksdb-dbbench-"+policy_name+"-"+std::to_string(round));
    std::error_code ec;
    std::filesystem::remove_all(path,ec);

    auto statistics=CreateDBStatistics();
    Options options;
    options.create_if_missing=true;
    options.compression=kNoCompression;
    options.write_buffer_size=32u*1024u*1024u;
    options.statistics=statistics;

    BlockBasedTableOptions table_options;
    table_options.no_block_cache=true;
    table_options.filter_policy=std::move(policy);
    options.table_factory.reset(NewBlockBasedTableFactory(table_options));

    Result result;
    std::unique_ptr<DB> db;
    Require(DB::Open(options,path.string(),&db).ok(),"DB::Open failed for "+policy_name);
    result.write_flush_ms=Milliseconds([&] {
        for(const auto& key:keys) {
            const auto status=db->Put(WriteOptions(),key,value);
            Require(status.ok(),"DB::Put failed: "+status.ToString());
        }
        const auto status=db->Flush(FlushOptions());
        Require(status.ok(),"DB::Flush failed: "+status.ToString());
    });
    db.reset();

    Require(DB::Open(options,path.string(),&db).ok(),"DB::Open(reopen) failed for "+policy_name);
    Require(db->GetIntProperty("rocksdb.total-sst-files-size",&result.sst_bytes),
            "RocksDB did not report total SST bytes");

    const auto useful_before=statistics->getTickerCount(BLOOM_FILTER_USEFUL);
    const auto positive_before=statistics->getTickerCount(BLOOM_FILTER_FULL_POSITIVE);
    const auto true_before=statistics->getTickerCount(BLOOM_FILTER_FULL_TRUE_POSITIVE);

    result.hit_read_ms=Milliseconds([&] {
        for(std::size_t i=0;i<query_count;++i) {
            const auto& key=keys[i%keys.size()];
            std::string actual;
            const auto status=db->Get(ReadOptions(),key,&actual);
            Require(status.ok(),"positive DB::Get failed: "+status.ToString());
            Require(actual==value,"positive DB::Get returned incorrect value");
        }
    });

    result.miss_read_ms=Milliseconds([&] {
        for(std::size_t i=0;i<query_count;++i) {
            const auto key="missing-key-"+std::to_string(i);
            std::string actual;
            const auto status=db->Get(ReadOptions(),key,&actual);
            Require(status.IsNotFound(),"negative DB::Get did not return NotFound");
        }
    });

    result.bloom_useful=statistics->getTickerCount(BLOOM_FILTER_USEFUL)-useful_before;
    result.bloom_full_positive=statistics->getTickerCount(BLOOM_FILTER_FULL_POSITIVE)-positive_before;
    result.bloom_true_positive=statistics->getTickerCount(BLOOM_FILTER_FULL_TRUE_POSITIVE)-true_before;
    Require(result.bloom_full_positive>=result.bloom_true_positive,
            "Bloom true-positive counter exceeded full-positive counter");
    result.bloom_false_positive=result.bloom_full_positive-result.bloom_true_positive;
    result.bloom_checks=result.bloom_useful+result.bloom_full_positive;
    const auto negatives=result.bloom_useful+result.bloom_false_positive;
    if(negatives!=0) {
        result.observed_fp_rate=static_cast<double>(result.bloom_false_positive)/
                                static_cast<double>(negatives);
    }

    db.reset();
    const auto destroy=DestroyDB(path.string(),options);
    Require(destroy.ok(),"DestroyDB failed: "+destroy.ToString());
    return result;
}

void Print(const char* name,std::size_t round,std::size_t keys,
           std::size_t queries,const Result& r) {
    std::cout<<name<<','<<round<<','<<keys<<','<<queries<<','
      <<std::fixed<<std::setprecision(3)
      <<r.write_flush_ms<<','<<r.hit_read_ms<<','<<r.miss_read_ms<<','
      <<r.sst_bytes<<','<<r.bloom_useful<<','<<r.bloom_full_positive<<','
      <<r.bloom_true_positive<<','<<r.bloom_false_positive<<','
      <<r.bloom_checks<<','<<r.observed_fp_rate<<'\n';
}

std::size_t ParsePositive(const char* text,std::size_t fallback) {
    if(text==nullptr) return fallback;
    const auto value=std::stoull(text);
    if(value==0) throw std::invalid_argument("benchmark arguments must be positive");
    return static_cast<std::size_t>(value);
}

} // namespace

int main(int argc,char** argv) {
    try {
        const auto rounds=ParsePositive(argc>1?argv[1]:nullptr,21);
        const auto key_count=ParsePositive(argc>2?argv[2]:nullptr,50000);
        const auto query_count=ParsePositive(argc>3?argv[3]:nullptr,50000);
        std::vector<std::string> keys;
        keys.reserve(key_count);
        for(std::size_t i=0;i<key_count;++i) {
            keys.push_back("db-key-"+std::to_string(i));
        }
        const std::string value(128,'v');

        std::shared_ptr<const FilterPolicy> rocks_policy(NewBloomFilterPolicy(9.9));
        std::cout<<"policy,round,keys,queries,write_flush_ms,hit_read_ms,miss_read_ms,"
                   "sst_bytes,bloom_useful,bloom_full_positive,bloom_true_positive,"
                   "bloom_false_positive,bloom_checks,observed_false_positive_rate\n";
        for(std::size_t round=0;round<rounds;++round) {
            auto infra_policy=std::make_shared<const InfraBloomFilterPolicy>(
                9.9,0x123456789abcdef0ULL);
            if((round&1u)==0) {
                Print("rocksdb_builtin",round,key_count,query_count,
                      RunPolicy("rocksdb",rocks_policy,round,keys,value,query_count));
                Print("infra_adapter",round,key_count,query_count,
                      RunPolicy("infra",infra_policy,round,keys,value,query_count));
            } else {
                Print("infra_adapter",round,key_count,query_count,
                      RunPolicy("infra",infra_policy,round,keys,value,query_count));
                Print("rocksdb_builtin",round,key_count,query_count,
                      RunPolicy("rocksdb",rocks_policy,round,keys,value,query_count));
            }
        }
        return 0;
    } catch(const std::exception& error) {
        std::cerr<<"infra_rocksdb_db_workload_benchmark: "<<error.what()<<'\n';
        return 1;
    }
}
