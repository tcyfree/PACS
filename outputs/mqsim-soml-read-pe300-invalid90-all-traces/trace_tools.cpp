#include <algorithm>
#include <array>
#include <charconv>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

using U = std::uint64_t;
using Row = std::array<U, 5>;

bool read_record(const std::string& line, Row& r) {
    const char *p = line.data(), *end = p + line.size();
    for (U& v : r) {
        while (p < end && std::isspace(static_cast<unsigned char>(*p))) ++p;
        auto value = std::from_chars(p, end, v);
        if (value.ec != std::errc() || (value.ptr < end && !std::isspace(static_cast<unsigned char>(*value.ptr)))) return false;
        p = value.ptr;
    }
    return line.find('\0') == std::string::npos && r[4] <= 1;
}

int convert(const char* target, U tick, U den, bool sort_input, U logical_sectors) {
    if (logical_sectors < 2) throw std::runtime_error("logical sector count is too small");
    const U end = logical_sectors - 1;
    std::ofstream dst(target, std::ios::binary);
    dst.exceptions(std::ios::badbit | std::ios::failbit);
    std::vector<Row> rows;
    U reads=0, writes=0, sectors=0, pages=0, bad=0, zero=0, line_no=0, time0=0, last=0, inversions=0, prev_raw=0, accepted=0;
    std::vector<U> rejected;
    auto emit = [&](const Row& r) {
        if (!reads && !writes) time0=r[0];
        if (r[0]<time0 || r[0]<last) throw std::runtime_error("unordered input");
        last=r[0];
        U t = 1 + (r[0]-time0)*tick/den;
        Row out{t,r[1],r[2],r[3],r[4]};
        char buf[128], *at=buf;
        for (U v:out) {at=std::to_chars(at,buf+sizeof(buf),v).ptr; *at++=' ';}
        at[-1]='\n'; dst.write(buf,at-buf);
        sectors+=r[3];
        if (r[4]) ++reads;
        else {
            ++writes;
            U lba=r[2]<=end?r[2]:r[2]%end;
            U len=r[3];
            U first=std::min(len,end+1-lba);
            pages+=(lba%32+first+31)/32;
            if (len>first) pages+=(1+len-first+31)/32;
        }
    };
    std::string line;
    while (std::getline(std::cin,line)) {
        ++line_no;
        Row r{};
        if (!read_record(line,r) || r[3]==0) {
            if (!r[3] && read_record(line,r)) ++zero; else ++bad;
            if (rejected.size()<32) rejected.push_back(line_no);
            continue;
        }
        if (r[3]>65535) throw std::runtime_error("size exceeds the NVMe length field at line "+std::to_string(line_no));
        if (accepted && r[0]<prev_raw) { ++inversions; if (!sort_input) return 3; }
        prev_raw=r[0]; ++accepted;
        if (sort_input) rows.push_back(r); else emit(r);
    }
    if (std::cin.bad()) throw std::runtime_error("source read failed");
    if (sort_input) {
        std::stable_sort(rows.begin(),rows.end(),[](const Row& a,const Row& b){return a[0]<b[0];});
        for (const Row& r:rows) emit(r);
    }
    dst.close();
    std::cout<<"{\"reads\":"<<reads<<",\"writes\":"<<writes<<",\"write_pages\":"<<pages<<",\"sectors\":"<<sectors
             <<",\"span_ns\":"<<(last-time0)*tick/den<<",\"malformed_rows\":"<<bad<<",\"zero_sector_rows\":"<<zero
             <<",\"timestamp_inversions\":"<<inversions<<",\"raw_lines\":"<<line_no<<",\"rejected_line_examples\":[";
    for (size_t i=0;i<rejected.size();++i) std::cout<<(i?",":"")<<rejected[i];
    std::cout<<"]}\n"; return 0;
}

void samples(const char* path,U expected) {
    FILE* f=std::fopen(path,"rb"); if(!f) throw std::runtime_error("missing samples");
    std::vector<U> a; a.reserve(expected); unsigned __int128 total=0;
    std::array<char,65536> buf; size_t n; U value=0; bool digits=false;
    while ((n=std::fread(buf.data(),1,buf.size(),f))) {
        for (size_t i=0;i<n;++i) {
            char c=buf[i];
            if(c==',' && digits){a.push_back(value);total+=value;value=0;digits=false;}
            else if(c>='0' && c<='9'){digits=true;value=value*10+(c-'0');}
            else throw std::runtime_error("invalid sample");
        }
    }
    if (std::ferror(f)) throw std::runtime_error("sample read failed");
    std::fclose(f);
    if(digits){a.push_back(value);total+=value;}
    if(a.size()!=expected) throw std::runtime_error("wrong sample count "+std::to_string(a.size())+" vs "+std::to_string(expected));
    std::string sum;
    do {sum.push_back('0'+total%10);total/=10;} while(total);
    std::reverse(sum.begin(),sum.end()); std::cout<<sum;
    for (U p:{990,999}) {
        if(!expected){ std::cout<<" null"; continue;}
        U pos=(expected*p+999)/1000-1;
        std::nth_element(a.begin(),a.begin()+pos,a.end());
        std::cout<<" "<<a[pos];
    }
    std::cout<<"\n";
}

int main(int argc,char** argv) {
    std::ios::sync_with_stdio(false); std::cin.tie(nullptr);
    try {
        if((argc==6 || argc==7) && std::string(argv[1])=="convert")
            return convert(argv[2],std::stoull(argv[3]),std::stoull(argv[4]),std::string(argv[5])=="sort",
                           argc==7 ? std::stoull(argv[6]) : 423788544ULL);
        if(argc==4 && std::string(argv[1])=="samples"){samples(argv[2],std::stoull(argv[3])); return 0;}
        throw std::runtime_error("invalid arguments");
    } catch(const std::exception& e){std::cerr<<e.what()<<"\n";return 1;}
}
