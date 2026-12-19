#include "infra/cache/sharded_lru_cache.hpp"
#include "infra/containers/skip_list.hpp"
#include "infra/core/byte_view.hpp"
#include "infra/filter/bloom_filter.hpp"
#include <algorithm>
#include <atomic>
#include <barrier>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>
namespace {
using Clock=std::chrono::steady_clock;
struct Options{std::size_t rounds=11,ops=10000;std::string raw;};
struct Mix{std::string_view name;std::size_t hits,misses,updates;};
constexpr Mix mixes[]={{"read_dominant",80,10,10},{"balanced",60,10,30},{"update_heavy",40,10,50}};
bool Parse(std::string_view s,std::size_t& out){std::size_t n=0;auto [p,e]=std::from_chars(s.data(),s.data()+s.size(),n);if(e!=std::errc{}||p!=s.data()+s.size()||!n)return false;out=n;return true;}
double Median(const std::vector<double>& v){auto m=v.size()/2;return v.size()%2?(v[m]):(v[m-1]+v[m])/2;}
double P95(const std::vector<double>& v){auto r=static_cast<std::size_t>(std::ceil(.95*v.size()));return v[std::max<std::size_t>(1,r)-1];}
std::string Key(std::size_t i){auto n=std::to_string(i);return "account/"+std::string(8-n.size(),'0')+n;}
infra::ByteView Bytes(std::string_view s){return{reinterpret_cast<const std::byte*>(s.data()),s.size()};}
class Data{
public:
 explicit Data(std::size_t n):keys(n),misses(n),base(n),updated(n),cache(n*256,16){
  infra::filter::BloomFilterBuilder b(10,0x71a9u);
  for(std::size_t i=0;i<n;++i){keys[i]=Key(i);misses[i]="unknown-account/"+std::to_string(i);base[i]=std::make_shared<const std::string>("account="+std::to_string(i)+";balance="+std::to_string(50000+i*13)+";status=active;region=eu-west");updated[i]=std::make_shared<const std::string>("account="+std::to_string(i)+";balance="+std::to_string(60000+i*17)+";status=updated;region=eu-west");b.Add(Bytes(keys[i]));if(!index.Insert(keys[i],i)||!cache.Insert(keys[i],base[i],base[i]->size()))throw std::runtime_error("dataset initialization failed");}
  bloom=std::move(b).Finish();
 }
 void Run(const Mix& mix,std::size_t nt,const Options& opt,std::ofstream& raw){
  std::vector<double> samples;samples.reserve(opt.rounds);std::uint64_t digest=0;
  for(std::size_t round=0;round<opt.rounds;++round){
   std::barrier start(static_cast<std::ptrdiff_t>(nt+1)),done(static_cast<std::ptrdiff_t>(nt+1));std::vector<std::thread> workers;workers.reserve(nt);
   std::atomic<std::uint64_t> sum{0},hits{0},misses_count{0},writes{0},errors{0};
   for(std::size_t t=0;t<nt;++t)workers.emplace_back([&,t]{std::uint64_t local=0;start.arrive_and_wait();
    for(std::size_t op=0;op<opt.ops;++op){auto seq=op*131u+t*977u+round*37u;auto id=seq%keys.size(),pick=seq%100u;
     if(pick<mix.updates){if(cache.Insert(keys[id],updated[id],updated[id]->size())){writes.fetch_add(1);local+=updated[id]->size();}else errors.fetch_add(1);}
     else if(pick<mix.updates+mix.misses){auto& k=misses[id];if(bloom.MightContain(Bytes(k))&&index.Find(k))errors.fetch_add(1);else{misses_count.fetch_add(1);local+=k.size();}}
     else{auto& k=keys[id];if(!bloom.MightContain(Bytes(k))){errors.fetch_add(1);continue;}auto found=index.Find(k);if(!found||*found!=id){errors.fetch_add(1);continue;}auto value=cache.Lookup(k);if(!value){if(!cache.Insert(k,base[id],base[id]->size())){errors.fetch_add(1);continue;}value=base[id];}hits.fetch_add(1);local+=value->size();if(!value->empty())local+=static_cast<unsigned char>((*value)[id%value->size()]);}
    }sum.fetch_add(local);done.arrive_and_wait();
   });
   auto begin=Clock::now();start.arrive_and_wait();done.arrive_and_wait();auto end=Clock::now();for(auto& t:workers)t.join();
   auto total=opt.ops*nt;auto elapsed=std::chrono::duration<double,std::nano>(end-begin).count();samples.push_back(elapsed/total);digest^=sum.load()+round;
   if(errors.load()||hits.load()+misses_count.load()+writes.load()!=total||cache.TotalCharge()>keys.size()*256)throw std::runtime_error("workload invariant failed");
  }
  auto sorted=samples;std::sort(sorted.begin(),sorted.end());auto med=Median(sorted),p95=P95(sorted);
  std::cout<<mix.name<<','<<keys.size()<<','<<mix.hits<<','<<mix.misses<<','<<mix.updates<<','<<nt<<','<<opt.rounds<<','<<opt.ops<<','<<std::fixed<<std::setprecision(2)<<med<<','<<p95<<','<<std::setprecision(0)<<1e9/med<<','<<digest<<','<<cache.Size()<<','<<cache.TotalCharge()<<'\n';
  if(raw)for(std::size_t r=0;r<samples.size();++r)raw<<mix.name<<','<<keys.size()<<','<<nt<<','<<r<<','<<std::fixed<<std::setprecision(2)<<samples[r]<<'\n';
 }
 std::vector<std::string> keys,misses;std::vector<std::shared_ptr<const std::string>> base,updated;infra::containers::SkipList<std::string,std::uint64_t> index;infra::filter::BloomFilter bloom;infra::cache::ShardedLRUCache<std::string,std::string> cache;
};
}
int main(int argc,char** argv){
 Options o;for(int i=1;i<argc;++i){std::string_view a(argv[i]);if(a!="--rounds"&&a!="--operations"&&a!="--raw-samples"){std::cerr<<"invalid option\n";return 2;}if(++i>=argc)return 2;std::string_view v(argv[i]);if(a=="--raw-samples")o.raw=v;else{std::size_t n=0;if(!Parse(v,n)||n>1000000000u||(a=="--rounds"&&n>1000u))return 2;if(a=="--rounds")o.rounds=n;else o.ops=n;}}
 std::ofstream raw;if(!o.raw.empty()){raw.open(o.raw);if(!raw)return 2;raw<<"workload,items,threads,round,ns_op\n";}
#if defined(__clang__)
 constexpr std::string_view compiler="Clang " __clang_version__;
#elif defined(__GNUC__)
 constexpr std::string_view compiler="GCC " __VERSION__;
#elif defined(_MSC_VER)
 constexpr std::string_view compiler="MSVC";
#else
 constexpr std::string_view compiler="unknown";
#endif
#if defined(__aarch64__)||defined(_M_ARM64)
 constexpr std::string_view arch="arm64";
#elif defined(__x86_64__)||defined(_M_X64)
 constexpr std::string_view arch="x64";
#else
 constexpr std::string_view arch="other";
#endif
 std::cout<<"# compiler="<<compiler<<",cxx=23,clock=steady_clock,arch="<<arch<<",seed=0x71a9\n";
 std::cout<<"workload,items,read_hit_pct,read_miss_pct,update_pct,threads,rounds,operations_per_thread,median_ns_op,p95_ns_op,median_ops_second,checksum,cache_size,cache_charge\n";
 for(auto n:{1024u,16384u,65536u}){Data d(n);for(auto& m:mixes){d.Run(m,1,o,raw);d.Run(m,4,o,raw);}}return 0;
}
