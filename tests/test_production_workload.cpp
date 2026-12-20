#include "infra/cache/sharded_lru_cache.hpp"
#include "infra/codec/crc32c.hpp"
#include "infra/compression/registry.hpp"
#include "infra/containers/skip_list.hpp"
#include "infra/encoding/byte_codec.hpp"
#include "infra/encoding/prefix_block.hpp"
#include "infra/filter/bloom_filter.hpp"
#include "infra/hash/xxh64.hpp"
#include "infra/io/native_file_system.hpp"
#include "infra/observability/metrics.hpp"
#include "infra/observability/tracing.hpp"
#include "test_support.hpp"
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <system_error>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {
using namespace infra;
ByteView Bytes(std::string_view s) { return {reinterpret_cast<const std::byte*>(s.data()),s.size()}; }
class TempDir final {
public:
    TempDir() {
        static std::atomic<std::uint64_t> sequence{0};
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path() /
            ("infra-p6-" + std::to_string(stamp) + "-" +
             std::to_string(sequence.fetch_add(1, std::memory_order_relaxed)));
        std::error_code error;
        if (!std::filesystem::create_directory(path_, error) || error) {
            throw std::runtime_error(
                "could not create P6 temporary directory: " + error.message());
        }
    }
    ~TempDir(){std::error_code ec;std::filesystem::remove_all(path_,ec);}
    const std::filesystem::path& Path()const{return path_;}
private: std::filesystem::path path_;
};
class Rle final:public compression::Codec {
public:
    std::string_view Id()const noexcept override{return "p6-rle";}
    compression::CodecResult Compress(std::span<const std::byte> in)const override{
        compression::Bytes out;
        for(std::size_t i=0;i<in.size();){std::size_t n=1;while(i+n<in.size()&&in[i+n]==in[i]&&n<255)++n;out.push_back(static_cast<std::byte>(n));out.push_back(in[i]);i+=n;}
        return out;
    }
    compression::CodecResult Decompress(std::span<const std::byte> in,std::optional<std::size_t> expected,std::size_t limit)const override{
        if(in.size()%2)return std::unexpected(compression::Error{compression::ErrorCode::codec_failure,"truncated RLE"});
        compression::Bytes out;
        for(std::size_t i=0;i<in.size();i+=2){auto n=std::to_integer<std::size_t>(in[i]);if(!n||out.size()>limit||n>limit-out.size())return std::unexpected(compression::Error{compression::ErrorCode::output_limit_exceeded,"RLE limit"});out.insert(out.end(),n,in[i+1]);}
        if(expected&&out.size()!=*expected)return std::unexpected(compression::Error{compression::ErrorCode::size_mismatch,"RLE size mismatch"});
        return out;
    }
};
std::string Key(std::size_t id){auto n=std::to_string(id);return "customer/"+std::string(5-n.size(),'0')+n;}
std::vector<std::byte> Encode(std::size_t id){
    encoding::ByteWriter w;w.WriteU16LE(1);w.WriteU64LE(id);w.WriteU64LE(90000+id*31);w.WriteVarint32(static_cast<std::uint32_t>(id%7));
    const auto region="region-"+std::to_string(id%8);w.WriteLengthPrefixedBytes(Bytes(region));const std::string note(64,'A');w.WriteLengthPrefixedBytes(Bytes(note));return std::move(w).Release();
}
std::vector<std::byte> ReadAll(io::IReadableFile& f){
    std::vector<std::byte> out(static_cast<std::size_t>(f.Size()));std::size_t off=0;
    while(off<out.size()){auto n=f.ReadAt(off,MutableByteView(out).subspan(off));INFRA_CHECK(n&&*n>0);off+=*n;}return out;
}
class Sink final:public observability::ITraceSink{
public:Status OnSpanEnd(const observability::SpanRecord&)override{calls.fetch_add(1);return{};}
std::atomic<int> calls{0};
};

void TestProductionComposition(){
    constexpr std::size_t count=256;
    TempDir dir;io::NativeFileSystem fs;
    encoding::PrefixBlockBuilder builder(12);filter::BloomFilterBuilder bloom_builder(10,0x651u);
    containers::SkipList<std::string,std::uint64_t> index;
    for(std::size_t i=0;i<count;++i){auto k=Key(i);auto v=Encode(i);INFRA_CHECK(builder.Add(Bytes(k),v));bloom_builder.Add(Bytes(k));INFRA_CHECK(index.Insert(k,i));}
    auto block=builder.Finish();auto bloom=std::move(bloom_builder).Finish();
    compression::Registry registry;INFRA_CHECK(registry.Register(std::make_shared<Rle>()));
    auto compressed=registry.Compress("p6-rle",block);INFRA_CHECK(compressed&&compressed->compressed());
    constexpr std::uint64_t seed=0x9a71u;
    encoding::ByteWriter frame;frame.WriteBytes(Bytes(std::string_view("INFRAP6\0",8)));
    frame.WriteU32LE(1);frame.WriteU64LE(block.size());frame.WriteU32LE(codec::CRC32C::Compute(block));
    frame.WriteU64LE(hash::XXH64::Compute(block,seed));INFRA_CHECK(frame.WriteLengthPrefixedBytes(Bytes(compressed->codec_id)));
    INFRA_CHECK(frame.WriteLengthPrefixedBytes(compressed->bytes));
    const auto dest=dir.Path()/"customers.bin",stage=dir.Path()/"customers.tmp";
    auto old=fs.OpenWrite(dest,io::WriteMode::truncate);INFRA_CHECK(old);INFRA_CHECK((*old)->Append(Bytes("old")));INFRA_CHECK((*old)->Sync());old->reset();
    auto w=fs.OpenWrite(stage,io::WriteMode::truncate);INFRA_CHECK(w);INFRA_CHECK((*w)->Append(frame.View()));INFRA_CHECK((*w)->Flush());INFRA_CHECK((*w)->Sync());w->reset();
    INFRA_CHECK(fs.AtomicReplace(stage,dest));auto ds=fs.SyncDirectory(dir.Path());INFRA_CHECK(ds&&( *ds==io::DirectorySyncResult::synced||*ds==io::DirectorySyncResult::not_supported));
    auto r=fs.OpenRead(dest);INFRA_CHECK(r);auto bytes=ReadAll(**r);encoding::ByteReader fr(bytes);
    std::span<const std::byte> magic,cid,payload;std::uint32_t version=0,crc=0;std::uint64_t size=0,hashv=0;
    INFRA_CHECK(fr.ReadBytes(8,&magic));INFRA_CHECK(std::string_view(reinterpret_cast<const char*>(magic.data()),8)==std::string_view("INFRAP6\0",8));
    INFRA_CHECK(fr.ReadU32LE(&version)&&version==1);INFRA_CHECK(fr.ReadU64LE(&size));INFRA_CHECK(fr.ReadU32LE(&crc));INFRA_CHECK(fr.ReadU64LE(&hashv));
    INFRA_CHECK(fr.ReadLengthPrefixedBytes(32,&cid));INFRA_CHECK(fr.ReadLengthPrefixedBytes(4*1024*1024,&payload));INFRA_CHECK(fr.Empty());
    std::string codec_id(reinterpret_cast<const char*>(cid.data()),cid.size());
    auto decoded=registry.Decompress(codec_id,payload,static_cast<std::size_t>(size),4*1024*1024);INFRA_CHECK(decoded);
    INFRA_CHECK(codec::CRC32C::Compute(*decoded)==crc);INFRA_CHECK(hash::XXH64::Compute(*decoded,seed)==hashv);
    encoding::PrefixBlockReader block_reader(*decoded);INFRA_CHECK(block_reader.IsValid()&&block_reader.EntryCount()==count);

    cache::ShardedLRUCache<std::string,std::string> cache(64*1024,8);
    for(std::size_t i=0;i<count;++i)INFRA_CHECK(cache.Insert(Key(i),std::make_shared<const std::string>("customer-view-"+std::to_string(i)),32));
    auto sink=std::make_shared<Sink>();observability::Tracer tracer({sink});
    auto context=observability::ParseTraceParent("00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01");INFRA_CHECK(context);
    auto span=tracer.StartSpan("customer.read.batch",*context);INFRA_CHECK(span);
    observability::Counter reads;observability::Histogram latency({100,1000,10000});std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    for(int t=0;t<4;++t)threads.emplace_back([&,t]{
        for(int n=0;n<256;++n){
            const auto read_started = std::chrono::steady_clock::now();
            auto id=static_cast<std::size_t>((n*71+t*17)%count);
            auto k=Key(id);
            std::vector<std::byte> found;
            std::span<const std::byte> value;

            // Exercise the IReadableFile concurrency contract directly: all
            // workers share the same open handle and issue independent ReadAt calls.
            std::array<std::byte,32> file_slice{};
            const auto max_offset = bytes.size() - file_slice.size();
            const auto file_offset = (id * 17u + static_cast<std::size_t>(t)) %
                (max_offset + 1u);
            const auto positional = (**r).ReadAt(file_offset, file_slice);
            if (!positional || *positional != file_slice.size() ||
                !std::equal(file_slice.begin(), file_slice.end(),
                    bytes.begin() + static_cast<std::ptrdiff_t>(file_offset))) {
                failures.fetch_add(1);
                continue;
            }

            if(!bloom.MightContain(Bytes(k))||index.Find(k)!=id||!block_reader.Find(Bytes(k),&found,&value)||!cache.Lookup(k)){failures.fetch_add(1);continue;}
            encoding::ByteReader vr(value);std::uint16_t ver=0;std::uint64_t rid=0,balance=0;std::uint32_t status=0;std::span<const std::byte> region,note;
            const auto expected_region = "region-" + std::to_string(id % 8u);
            if(!vr.ReadU16LE(&ver)||!vr.ReadU64LE(&rid)||!vr.ReadU64LE(&balance)||!vr.ReadVarint32(&status)||!vr.ReadLengthPrefixedBytes(32,&region)||!vr.ReadLengthPrefixedBytes(128,&note)||!vr.Empty()||ver!=1||rid!=id||balance!=90000+id*31||status!=id%7||region.size()!=expected_region.size()||std::string_view(reinterpret_cast<const char*>(region.data()),region.size())!=expected_region||note.size()!=64||std::string_view(reinterpret_cast<const char*>(note.data()),note.size())!=std::string(64,'A'))failures.fetch_add(1);
            else{
                reads.Increment();
                const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - read_started).count();
                latency.Observe(elapsed > 0
                    ? static_cast<std::uint64_t>(elapsed) : std::uint64_t{0});
            }
        }
    });
    for(auto& t:threads)t.join();INFRA_CHECK(span->End());INFRA_CHECK(failures.load()==0);INFRA_CHECK(reads.Value()==1024);INFRA_CHECK(latency.Snapshot().count==1024);INFRA_CHECK(sink->calls.load()==1);

    auto log_result=fs.OpenWrite(dir.Path()/"updates.log",io::WriteMode::truncate);INFRA_CHECK(log_result);auto log=std::move(*log_result);
    std::atomic<int> append_errors{0};std::vector<std::thread> writers;
    for(std::uint32_t p=0;p<4;++p)writers.emplace_back([&,p]{for(std::uint32_t n=0;n<32;++n){encoding::ByteWriter rec;rec.WriteU32LE(p);rec.WriteU32LE(n);rec.WriteU64LE(p*1000+n);if(!log->Append(rec.View()))append_errors.fetch_add(1);}});
    for(auto& t:writers)t.join();INFRA_CHECK(append_errors.load()==0);INFRA_CHECK(log->Size()==4*32*16);INFRA_CHECK(log->Sync());log.reset();
    auto replay=fs.OpenRead(dir.Path()/"updates.log");INFRA_CHECK(replay);auto log_bytes=ReadAll(**replay);encoding::ByteReader lr(log_bytes);std::size_t records=0;
    std::array<std::array<bool,32>,4> seen{};
    while(!lr.Empty()){std::uint32_t p=0,n=0;std::uint64_t v=0;INFRA_CHECK(lr.ReadU32LE(&p)&&lr.ReadU32LE(&n)&&lr.ReadU64LE(&v));INFRA_CHECK(p<4&&n<32&&v==p*1000u+n);INFRA_CHECK(!seen[p][n]);seen[p][n]=true;++records;}
    INFRA_CHECK(records==128);
    for(const auto& producer:seen)for(const bool present:producer)INFRA_CHECK(present);
}
}
int main(){try{TestProductionComposition();std::cout<<"infra_production_workload_tests: PASS\n";return 0;}catch(const std::exception& e){std::cerr<<"infra_production_workload_tests: FAIL: "<<e.what()<<'\n';return 1;}}
