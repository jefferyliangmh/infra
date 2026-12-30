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

void Require(bool condition,const char* message) {
    if(!condition) throw std::runtime_error(message);
}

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
                 const std::vector<std::string>& missing_keys,
                 const std::string& value,
                 std::size_t query_count,
                 bool hit_first) {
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
            if(!status.ok()) {
                throw std::runtime_error("DB::Put failed: "+status.ToString());
            }
        }
        const auto status=db->Flush(FlushOptions());
        if(!status.ok()) {
            throw std::runtime_error("DB::Flush failed: "+status.ToString());
        }
    });
    db.reset();

    Require(DB::Open(options,path.string(),&db).ok(),"DB::Open(reopen) failed for "+policy_name);
    Require(db->GetIntProperty("rocksdb.total-sst-files-size",&result.sst_bytes),
            "RocksDB did not report total SST bytes");

    // 复用结果缓冲区并在计时外准备缺失 key，避免把字符串分配/格式化误计为 DB 读取成本。
    std::string actual;
    actual.reserve(value.size());
    const ReadOptions read_options;
    const auto run_hit = [&](std::size_t i) {
        actual.clear();
        const auto& key=keys[i%keys.size()];
        const auto status=db->Get(read_options,key,&actual);
        if(!status.ok()) {
            throw std::runtime_error("positive DB::Get failed: "+status.ToString());
        }
        Require(actual==value,"positive DB::Get returned incorrect value");
    };
    const auto run_miss = [&](std::size_t i) {
        actual.clear();
        const auto& key=missing_keys[i%missing_keys.size()];
        const auto status=db->Get(read_options,key,&actual);
        Require(status.IsNotFound(),"negative DB::Get did not return NotFound");
    };

    // 先交错预热命中与未命中路径，并在预热后才读取统计计数基线。
    for(std::size_t i=0;i<query_count;++i) {
        // 每对查询交替先后，让 hit/miss 两组各有相同次数成为最后访问的一组。
        if((i&1u)==0) {
            run_hit(i);
            run_miss(i);
        } else {
            run_miss(i);
            run_hit(i);
        }
    }

    const auto useful_before=statistics->getTickerCount(BLOOM_FILTER_USEFUL);
    const auto positive_before=statistics->getTickerCount(BLOOM_FILTER_FULL_POSITIVE);
    const auto true_before=statistics->getTickerCount(BLOOM_FILTER_FULL_TRUE_POSITIVE);

    const auto measure_hit = [&] {
        result.hit_read_ms=Milliseconds([&] {
            for(std::size_t i=0;i<query_count;++i) run_hit(i);
        });
    };
    const auto measure_miss = [&] {
        result.miss_read_ms=Milliseconds([&] {
            for(std::size_t i=0;i<query_count;++i) run_miss(i);
        });
    };
    // 两种路径每轮反转先后，避免固定热/冷顺序偏置。
    if(hit_first) {
        measure_hit();
        measure_miss();
    } else {
        measure_miss();
        measure_hit();
    }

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

void Print(const char* name,std::size_t round,bool hit_first,
           std::size_t keys,std::size_t queries,const Result& r) {
    std::cout<<name<<','<<round<<','
      <<(hit_first?"hit_first":"miss_first")<<','<<keys<<','<<queries<<','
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
        std::vector<std::string> missing_keys;
        missing_keys.reserve(query_count);
        for(std::size_t i=0;i<query_count;++i) {
            // 与 "db-key-" 前缀等长，避免命中/未命中 key 长度不同影响哈希成本。
            missing_keys.push_back("no-key-"+std::to_string(i));
        }

        std::shared_ptr<const FilterPolicy> rocks_policy(NewBloomFilterPolicy(9.9));
        std::cout<<"policy,round,query_order,keys,queries,write_flush_ms,hit_read_ms,miss_read_ms,"
                   "sst_bytes,bloom_useful,bloom_full_positive,bloom_true_positive,"
                   "bloom_false_positive,bloom_checks,observed_false_positive_rate\n";
        for(std::size_t round=0;round<rounds;++round) {
            auto infra_policy=std::make_shared<const InfraBloomFilterPolicy>(
                9.9,0x123456789abcdef0ULL);
            const auto phase=round%4u;
            const bool rocks_first=phase==0u || phase==2u;
            const bool hit_first=phase==0u || phase==3u;
            if(rocks_first) {
                const auto rocks_result=RunPolicy("rocksdb",rocks_policy,round,
                    keys,missing_keys,value,query_count,hit_first);
                Print("rocksdb_builtin",round,hit_first,key_count,query_count,rocks_result);
                const auto infra_result=RunPolicy("infra",infra_policy,round,
                    keys,missing_keys,value,query_count,hit_first);
                Print("infra_adapter",round,hit_first,key_count,query_count,infra_result);
            } else {
                const auto infra_result=RunPolicy("infra",infra_policy,round,
                    keys,missing_keys,value,query_count,hit_first);
                Print("infra_adapter",round,hit_first,key_count,query_count,infra_result);
                const auto rocks_result=RunPolicy("rocksdb",rocks_policy,round,
                    keys,missing_keys,value,query_count,hit_first);
                Print("rocksdb_builtin",round,hit_first,key_count,query_count,rocks_result);
            }
        }
        return 0;
    } catch(const std::exception& error) {
        std::cerr<<"infra_rocksdb_db_workload_benchmark: "<<error.what()<<'\n';
        return 1;
    }
}
