#include "infra_bloom_filter_policy.hpp"
#include <rocksdb/table.h>
#include <table/block_based/filter_policy_internal.h>
#include <chrono>
#include <iomanip>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>
namespace {
using namespace ROCKSDB_NAMESPACE;
using Clock=std::chrono::steady_clock;
struct R { double build{},query{}; std::size_t bytes{},fp{},positive{}; };
R Run(const FilterPolicy& p,const FilterBuildingContext& ctx,
      const std::vector<std::string>& keys,std::size_t queries) {
    R r; std::unique_ptr<FilterBitsBuilder>b(p.GetBuilderWithContext(ctx));
    auto t0=Clock::now(); for(const auto& k:keys)b->AddKey(Slice(k));
    std::unique_ptr<const char[]> storage; auto encoded=b->Finish(&storage); auto t1=Clock::now();
    r.build=std::chrono::duration<double,std::milli>(t1-t0).count(); r.bytes=encoded.size();
    std::unique_ptr<FilterBitsReader>reader(p.GetFilterBitsReader(encoded));
    auto q0=Clock::now();
    for(std::size_t i=0;i<queries;++i){auto k="absent-"+std::to_string(i);r.fp+=reader->MayMatch(Slice(k));}
    for(const auto& k:keys)r.positive+=reader->MayMatch(Slice(k));
    auto q1=Clock::now();r.query=std::chrono::duration<double,std::milli>(q1-q0).count();return r;
}
std::size_t Arg(char* p,std::size_t d){if(!p)return d;auto n=std::stoull(p);if(!n)throw std::invalid_argument("zero argument");return n;}
void Print(const char*n,std::size_t round,std::size_t keys,std::size_t queries,const R&r){
    std::cout<<n<<','<<round<<','<<keys<<','<<queries<<','
      <<std::fixed<<std::setprecision(3)<<r.build<<','<<r.query<<','
      <<r.bytes<<','<<r.fp<<','<<r.positive<<'\n';
}
}
int main(int argc,char**argv){
 try{
    auto rounds=Arg(argc>1?argv[1]:nullptr,5),n=Arg(argc>2?argv[2]:nullptr,100000),
         q=Arg(argc>3?argv[3]:nullptr,100000);
    std::vector<std::string>keys;keys.reserve(n);
    for(std::size_t i=0;i<n;++i)keys.push_back("present-"+std::to_string(i));
    BlockBasedTableOptions opts;FilterBuildingContext ctx(opts);
    std::unique_ptr<const FilterPolicy>rocks(NewBloomFilterPolicy(9.9));
    InfraBloomFilterPolicy infra(9.9,0);
    std::cout<<"policy,round,keys,queries,build_ms,query_ms,filter_bytes,false_positives,positives\n";
    for(std::size_t i=0;i<rounds;++i){
      if((i&1u)==0){Print("rocksdb_builtin",i,n,q,Run(*rocks,ctx,keys,q));Print("infra_adapter",i,n,q,Run(infra,ctx,keys,q));}
      else{Print("infra_adapter",i,n,q,Run(infra,ctx,keys,q));Print("rocksdb_builtin",i,n,q,Run(*rocks,ctx,keys,q));}
    }
    return 0;
 }catch(const std::exception&e){std::cerr<<"benchmark failed: "<<e.what()<<'\n';return 1;}
}
