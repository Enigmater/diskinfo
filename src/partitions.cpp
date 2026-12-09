#include "disk.hpp"
#include <algorithm>
#include <iostream>
#include <set>
#include <cstring>

namespace {
bool extended(uint64_t t) { return t==0x05 || t==0x0f || t==0x85; }
std::string mbrType(uint64_t t) {
    std::string s="0x"+hex(t,2);
    if(t==7) s+=" (NTFS/exFAT/HPFS candidate)";
    if(t==0x83) s+=" (Linux filesystem candidate)";
    if(t==0xb || t==0xc) s+=" (FAT32 candidate)";
    if(extended(t)) s+=" (extended container)";
    return s;
}
void bounds(const Disk& d,uint64_t first,uint64_t count) {
    uint64_t total=d.size()/d.sector();
    require(first>0 && count>0 && first<total && count<=total-first,"Invalid partition bounds");
}
void noOverlap(const std::vector<Partition>& v) {
    auto sorted=v;
    std::sort(sorted.begin(),sorted.end(),[](const auto& a,const auto& b){return a.first<b.first;});
    for(size_t i=1;i<sorted.size();++i)
        require(add(sorted[i-1].first,sorted[i-1].sectors)<=sorted[i].first,"Overlapping partitions");
}
struct Gpt {
    Bytes h,entries;
    uint64_t first=0,last=0,entryLba=0,backup=0;
    uint32_t count=0,entrySize=0;
};
Gpt readGpt(const Disk& d,uint64_t lba) {
    uint64_t total=d.size()/d.sector(); Gpt g;
    g.h=d.read(mul(lba,d.sector()),d.sector());
    require(std::memcmp(g.h.data(),"EFI PART",8)==0,"GPT signature missing");
    require(le(g.h,8,4)==0x10000,"Unsupported GPT revision");
    uint64_t hs=le(g.h,12,4);
    require(hs>=92 && hs<=d.sector() && le(g.h,20,4)==0,"Invalid GPT header size/reserved field");
    Bytes check(g.h.begin(),g.h.begin()+static_cast<ptrdiff_t>(hs));
    std::fill(check.begin()+16,check.begin()+20,0);
    require(crc32(check)==le(g.h,16,4),"GPT header CRC32 mismatch");
    require(le(g.h,24,8)==lba,"GPT current LBA mismatch");
    g.backup=le(g.h,32,8);
    require(g.backup==(lba==1?total-1:1),"Invalid alternate GPT header LBA");
    g.first=le(g.h,40,8); g.last=le(g.h,48,8);
    require(g.first>=2 && g.first<=g.last && g.last<total-1,"Invalid GPT usable range");
    g.entryLba=le(g.h,72,8); g.count=static_cast<uint32_t>(le(g.h,80,4)); g.entrySize=static_cast<uint32_t>(le(g.h,84,4));
    require(g.count>0 && g.entrySize>=128 && power2(g.entrySize),"Invalid GPT entry layout");
    uint64_t bytes=mul(g.count,g.entrySize), sectors=add(bytes,d.sector()-1)/d.sector();
    require(bytes<=16*1024*1024,"GPT table exceeds supported 16 MiB limit");
    require(g.entryLba>1 && g.entryLba<total && sectors<=total-g.entryLba,"GPT table outside disk");
    uint64_t end=add(g.entryLba,sectors);
    require(lba==1 ? end<=g.first : (g.entryLba>g.last && end<=lba),"GPT metadata overlaps usable space/header");
    g.entries=d.read(mul(g.entryLba,d.sector()),static_cast<size_t>(bytes));
    require(crc32(g.entries)==le(g.h,88,4),"GPT entries CRC32 mismatch");
    return g;
}
std::vector<Partition> parseGpt(const Disk& d) {
    require(d.size()%d.sector()==0,"GPT disk length is not sector-aligned");
    Gpt primary,backup; std::string pe,be;
    try { primary=readGpt(d,1); } catch(const std::exception& e) { pe=e.what(); }
    try { backup=readGpt(d,d.size()/d.sector()-1); } catch(const std::exception& e) { be=e.what(); }
    require(pe.empty() || be.empty(),"Both GPT copies invalid: primary: "+pe+"; backup: "+be);
    if(pe.empty() && be.empty()) {
        require(guid(primary.h,56)==guid(backup.h,56) && primary.first==backup.first && primary.last==backup.last &&
                primary.count==backup.count && primary.entrySize==backup.entrySize && primary.entries==backup.entries,
                "Primary and backup GPT disagree");
    }
    std::cout<<"Partition scheme: GPT\n";
    if(!pe.empty()) std::cout<<"Warning: primary GPT invalid ("<<pe<<"); using backup\n";
    if(!be.empty()) std::cout<<"Warning: backup GPT invalid ("<<be<<")\n";
    const Gpt& g=pe.empty()?primary:backup;
    std::cout<<"Disk GUID: "<<guid(g.h,56)<<"\nGPT CRC32: valid (selected copy)\n";
    std::vector<Partition> out; std::set<std::string> ids;
    for(uint32_t i=0;i<g.count;++i) {
        size_t p=static_cast<size_t>(i)*g.entrySize;
        bool empty=true; for(size_t j=0;j<16;++j) if(g.entries[p+j]) empty=false;
        if(empty) continue;
        uint64_t first=le(g.entries,p+32,8),last=le(g.entries,p+40,8);
        require(first>=g.first && last<=g.last && first<=last,"GPT partition outside usable range");
        auto id=guid(g.entries,p+16);
        require(id!="00000000-0000-0000-0000-000000000000" && ids.insert(id).second,"Invalid/duplicate partition GUID");
        auto type=guid(g.entries,p);
        if(type=="EBD0A0A2-B9E5-4433-87C0-68B6B72699C7") type+=" (Microsoft basic data)";
        if(type=="0FC63DAF-8483-4772-8E79-3D69D8477DE4") type+=" (Linux filesystem)";
        Partition part{i+1,first,last-first+1,type,utf16(g.entries,p+56,36),false};
        std::cout<<"GPT entry "<<i+1<<": unique GUID="<<id<<", attributes=0x"<<hex(le(g.entries,p+48,8),16)<<'\n';
        out.push_back(part);
    }
    noOverlap(out); return out;
}
}
std::vector<Partition> partitions(const Disk& d) {
    require(d.size()>=mul(2,d.sector()),"Source too small for a partitioned disk");
    auto m=d.read(0,512); require(le(m,510,2)==0xaa55,"Missing MBR signature (expected whole disk, not a partition)");
    bool protective=false; unsigned used=0;
    for(size_t i=0;i<4;++i) { auto t=le(m,446+16*i+4,1); if(t) ++used; if(t==0xee) protective=true; }
    auto next=d.read(d.sector(),8);
    if(protective || std::memcmp(next.data(),"EFI PART",8)==0) {
        require(!protective || used==1,"Hybrid MBR/GPT is not supported"); return parseGpt(d);
    }
    std::cout<<"Partition scheme: MBR\nDisk signature: 0x"<<hex(le(m,440,4),8)<<'\n';
    std::vector<Partition> out,primary; uint64_t extBase=0,extSize=0;
    for(unsigned i=0;i<4;++i) {
        size_t p=446+16*i; uint64_t t=le(m,p+4,1),first=le(m,p+8,4),n=le(m,p+12,4),boot=le(m,p,1);
        if(!t) { require(!first && !n,"Nonempty unused MBR entry"); continue; }
        require(boot==0 || boot==0x80,"Invalid MBR boot flag"); bounds(d,first,n);
        Partition part{i+1,first,n,mbrType(t),"",boot==0x80}; primary.push_back(part);
        if(extended(t)) {
            require(!extBase,"Multiple extended containers unsupported"); extBase=first; extSize=n;
            std::cout<<"Extended container: slot "<<i+1<<", LBA="<<first<<", sectors="<<n<<'\n';
        } else out.push_back(part);
    }
    noOverlap(primary);
    std::set<uint64_t> seen; uint64_t current=extBase; unsigned number=5;
    while(current) {
        require(seen.size()<4096 && seen.insert(current).second,"EBR loop or chain limit exceeded");
        require(current>=extBase && current<add(extBase,extSize),"EBR outside extended container");
        auto e=d.read(mul(current,d.sector()),512); require(le(e,510,2)==0xaa55,"Invalid EBR signature");
        require(le(e,478+4,1)==0 && le(e,494+4,1)==0,"Unexpected third/fourth EBR entry");
        uint64_t t=le(e,450,1),relative=le(e,454,4),n=le(e,458,4);
        require(t && !extended(t) && relative>0,"Invalid logical partition entry");
        uint64_t first=add(current,relative); bounds(d,first,n);
        require(first>=extBase && add(first,n)<=add(extBase,extSize),"Logical partition outside extended container");
        auto boot=le(e,446,1); require(boot==0 || boot==0x80,"Invalid EBR boot flag");
        out.push_back({number++,first,n,mbrType(t),"",boot==0x80});
        auto linkType=le(e,466,1),link=le(e,470,4),linkSize=le(e,474,4);
        if(!linkType) { require(!link && !linkSize,"Invalid empty EBR link"); break; }
        require(extended(linkType) && link && linkSize,"Invalid EBR link");
        current=add(extBase,link);
        require(current<add(extBase,extSize) && linkSize<=add(extBase,extSize)-current,"EBR link outside container");
    }
    noOverlap(out);
    for(auto ebr:seen) for(const auto& p:out)
        require(ebr<p.first || ebr>=add(p.first,p.sectors),"EBR overlaps partition data");
    return out;
}
