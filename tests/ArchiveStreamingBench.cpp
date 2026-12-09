#include "common/archive.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>
int main(int argc, char** argv) {
  if(argc!=4)return 2;
  const auto path=Common::MakeArchivePath(argv[1],argv[2]);
  const auto pin=Common::OpenArchive(path);
  const auto meta=Common::GetArchiveInfo(path);
  if(!pin||!meta||meta->size<1048576)return 3;
  const unsigned workers=static_cast<unsigned>(std::atoi(argv[3]));
  std::atomic<bool> ok=true;
  std::vector<uint64_t> checks(workers);
  std::vector<std::thread> threads;
  const auto start=std::chrono::steady_clock::now();
  for(unsigned i=0;i<workers;++i)threads.emplace_back([&,i]{
    auto f=Common::OpenArchiveFile(path);
    if(!f){ok=false;return;}
    std::vector<unsigned char> data(1048576);
    uint64_t hash=0xcbf29ce484222325ULL;
    for(unsigned j=0;j<64;++j){
      const uint64_t off=((j*19ULL+i*7ULL)*1048576+12345)%(f->Size()-data.size());
      f->Seek(off);
      uint32_t got=0;f->Read(data.data(),data.size(),&got);
      if(got!=data.size()){ok=false;return;}
      for(unsigned char c:data)hash=(hash^c)*1099511628211ULL;
    }
    checks[i]=hash;
  });
  for(auto& t:threads)t.join();
  auto ms=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count();
  if(!ok)return 4;
  std::printf("workers=%u MiB=%u elapsed_ms=%.3f checks=",workers,workers*64,ms);
  for(auto x:checks)std::printf("%016llx,",(unsigned long long)x);
  std::puts("");return 0;
}
