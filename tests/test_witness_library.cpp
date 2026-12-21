// Exhaustively validate every complete truth table through four inputs using
// a separate scalar simulator (not the constructive builder).
#include "constructive.hpp"
#include "complexity_bounds.hpp"
#include "enumerated_bounds4.hpp"
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <vector>
using namespace synsat;
void require(bool ok,const char* what,int n,unsigned f){if(!ok)throw std::runtime_error(std::string(what)+" n="+std::to_string(n)+" tt="+std::to_string(f));}
bool simulates_xor2(const ConstructiveResult& w){
  if(!w.found)return false;
  for(int r=0;r<4;++r){std::vector<int> v{(r&1),((r>>1)&1)};
    for(auto g:w.gates){if(g.fanin0<0||g.fanin0>=g.fanin1||g.fanin1>=int(v.size()))return false;v.push_back((g.truth_table>>(v[g.fanin0]+2*v[g.fanin1]))&1);}
    int out=w.output_is_constant?w.constant_value:v.at(w.output_node)^static_cast<int>(w.output_inverted);
    if(out!=((6>>r)&1))return false;}
  return true;
}
struct CacheRun{ConstructiveResult w;std::string err;};
CacheRun run_xor2_cache(const std::string& path){
  struct CerrCapture{std::ostringstream sink;std::streambuf* old;CerrCapture():old(std::cerr.rdbuf(sink.rdbuf())){}~CerrCapture(){std::cerr.rdbuf(old);}};
  const std::vector<std::uint8_t> t{0,1,1,0},c{1,1,1,1};
  AigOptions o;o.witness_cache=path;
  CacheRun run;CerrCapture cap;run.w=construct_aig(2,t,c,3,3,o);run.err=cap.sink.str();return run;
}
int main(){try{
  AigOptions o;o.constructive=true;o.constructive_attempts=1;
  int all=0,exact=0;
  for(int n=0;n<=4;++n){int rows=1<<n;unsigned mask=(1u<<rows)-1;
    for(unsigned f=0;f<=mask;++f){std::vector<std::uint8_t> t(rows),c(rows,1);for(int r=0;r<rows;++r)t[r]=(f>>r)&1;
      auto w=construct_aig(n,t,c,15,15,o);require(w.found,"missing witness",n,f);require(w.attempts==0,"unexpected search",n,f);
      for(int r=0;r<rows;++r){std::vector<int> v;for(int i=0;i<n;++i)v.push_back((r>>i)&1);
        for(auto g:w.gates){require(g.fanin0>=0&&g.fanin0<g.fanin1&&g.fanin1<int(v.size()),"bad fanins",n,f);require(g.truth_table==2||g.truth_table==4||g.truth_table==8||g.truth_table==14,"bad operator",n,f);v.push_back((g.truth_table>>(v[g.fanin0]+2*v[g.fanin1]))&1);}
        int out=w.output_is_constant?w.constant_value:v.at(w.output_node)^static_cast<int>(w.output_inverted);require(out==t[r],"incorrect witness",n,f);
      }
      int size=int(w.gates.size()),lb=circuit_lower_bound(n,t,c);require(lb<=size,"bound exceeds witness",n,f);
      if(n<=3)require(lb==size,"small exact size mismatch",n,f);
      if(n==4){int e=detail::enumerated_bounds4[(f^(f&1?mask:0))>>1];if(e<=6)require(size==e,"enumerated size mismatch",n,f);}
      ++all;exact+=lb==size;
    }
  }
  std::cout<<"Exhaustive scalar witness validation: "<<all<<" truth tables; "<<exact<<" meet the independent mathematical lower bound.\n";
  // Witness-cache fault isolation (ADV-4): invalid lines are skipped and
  // counted in one warning; valid lines still load and are used, and a
  // poisoned entry for the queried target is never emitted.
  {
    namespace fs=std::filesystem;
    const auto stamp=std::chrono::steady_clock::now().time_since_epoch().count();
    const auto dir=fs::current_path()/("witness-cache-test-"+std::to_string(stamp));
    fs::create_directories(dir);
    struct Cleanup{const fs::path& directory;~Cleanup(){std::error_code ignored;fs::remove_all(directory,ignored);}} cleanup{dir};
    const std::string good="SW1 2 6 3 4 0 2 0 1 4 0 1 14 2 3\n";
    const std::string poison="SW1 2 6 3 4 0 2 0 1 4 0 1 2 2 3\n";
    const std::string bad_version="SX1 2 6 3 4 0 2 0 1 4 0 1 14 2 3\n";
    const std::string truncated="SW1 2 6 3 4 0 2 0 1 4 0";
    auto write=[&](const char* name,const std::string& content){
      auto path=dir/name;std::ofstream out(path);out<<content;require(bool(out),name,2,6);return path.string();};
    const std::string warn1="warning: ignored 1 invalid witness-cache line(s)\n";
    // (1) One corrupt line + one valid line for XOR2: valid entry is used.
    auto r1=run_xor2_cache(write("corrupt_then_good.txt",bad_version+good));
    require(r1.w.found&&r1.w.method=="witness-cache"&&simulates_xor2(r1.w),"cache valid line after corrupt line not used",2,6);
    require(r1.err==warn1,"expected single invalid-line warning",2,6);
    // (1b) Two invalid lines collapse into one aggregated warning.
    auto r1b=run_xor2_cache(write("two_bad_then_good.txt",bad_version+truncated+"\n"+good));
    require(r1b.w.found&&r1b.w.method=="witness-cache"&&simulates_xor2(r1b.w),"cache valid line after two bad lines not used",2,6);
    require(r1b.err=="warning: ignored 2 invalid witness-cache line(s)\n","expected aggregated invalid-line warning",2,6);
    // (2) Only entry for XOR2 is poisoned: fall back to a correct witness,
    // never the poisoned gates (last gate tt=2 instead of 14).
    auto r2=run_xor2_cache(write("poison_only.txt",poison));
    require(r2.w.found&&r2.w.method!="witness-cache"&&simulates_xor2(r2.w),"poisoned cache entry emitted or fallback failed",2,6);
    require(!(r2.w.gates.size()==3&&r2.w.gates[2].truth_table==2),"poisoned gates emitted",2,6);
    require(r2.err==warn1,"expected poisoned-line warning",2,6);
    // (3) Valid line followed by a truncated final line (no newline).
    auto r3=run_xor2_cache(write("good_then_truncated.txt",good+truncated));
    require(r3.w.found&&r3.w.method=="witness-cache"&&simulates_xor2(r3.w),"cache valid line before truncated line not used",2,6);
    require(r3.err==warn1,"expected truncated-line warning",2,6);
    // Header-only line: no usable entries, synthesis still proceeds.
    auto r4=run_xor2_cache(write("header_only.txt","SW1 2 6 3 4 0\n"));
    require(r4.w.found&&r4.w.method!="witness-cache"&&simulates_xor2(r4.w),"header-only cache not handled",2,6);
    require(r4.err==warn1,"expected header-only warning",2,6);
    // Missing and empty caches are silently ignored (unchanged behavior).
    auto r5=run_xor2_cache((dir/"missing.txt").string());
    require(r5.w.found&&r5.w.method!="witness-cache"&&simulates_xor2(r5.w)&&r5.err.empty(),"missing cache changed behavior",2,6);
    auto r6=run_xor2_cache(write("empty.txt",""));
    require(r6.w.found&&r6.w.method!="witness-cache"&&simulates_xor2(r6.w)&&r6.err.empty(),"empty cache changed behavior",2,6);
    std::cout<<"Witness-cache fault isolation: corrupt, poisoned, truncated and header-only lines skipped with one warning; valid entries and silently-missing/empty caches unchanged.\n";
  }
  }catch(const std::exception& e){std::cerr<<e.what()<<"\n";return 1;}
  return 0;
}
