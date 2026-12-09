#pragma once
#include <cstdint>
#include <cstddef>
#include <string>
#include <vector>
#include <stdexcept>
#include <limits>
using Bytes = std::vector<uint8_t>;
inline void require(bool ok, const std::string& s) { if(!ok) throw std::runtime_error(s); }
inline uint64_t add(uint64_t a,uint64_t b) { require(b<=UINT64_MAX-a,"Integer overflow"); return a+b; }
inline uint64_t mul(uint64_t a,uint64_t b) { require(!a || b<=UINT64_MAX/a,"Integer overflow"); return a*b; }
inline uint64_t le(const Bytes& b,size_t p,size_t n) {
    require(n<=8 && p<=b.size() && n<=b.size()-p,"Truncated structure");
    uint64_t v=0; for(size_t i=0;i<n;++i) v|=uint64_t(b[p+i])<<(8*i); return v;
}
inline bool power2(uint64_t v) { return v && !(v&(v-1)); }
uint32_t crc32(const Bytes& b);
std::string hex(uint64_t v,int width=0);
std::string utf16(const Bytes& b,size_t p,size_t units);
std::string cleanText(const Bytes& b,size_t p,size_t n);
std::string guid(const Bytes& b,size_t p);
class Disk {
public:
    explicit Disk(const std::string& path,uint32_t sectorOverride=0);
    ~Disk();
    Disk(const Disk&)=delete;
    Disk& operator=(const Disk&)=delete;
    Bytes read(uint64_t offset,size_t count) const;
    uint64_t size() const { return size_; }
    uint32_t sector() const { return sector_; }
    uint32_t physicalSector() const { return physicalSector_; }
    bool isDevice() const { return device_; }
private:
#ifdef _WIN32
    void* handle_=nullptr;
#else
    int fd_=-1;
#endif
    uint64_t size_=0;
    uint32_t sector_=512;
    uint32_t physicalSector_=0;
    bool device_=false;
    void rawRead(uint64_t offset,uint8_t* buffer,size_t count) const;
};
struct Partition {
    unsigned number=0;
    uint64_t first=0,sectors=0;
    std::string type,name;
    bool bootable=false;
};
std::vector<Partition> partitions(const Disk& disk);
void inspectFs(const Disk& disk,const Partition& p);
void showMft(const Disk& disk,const Partition& p,uint64_t start,uint64_t limit);
void listDisks();
class Volume {
public:
    Volume(const Disk& d,const Partition& p):disk(d),base(mul(p.first,d.sector())),length(mul(p.sectors,d.sector())) {
        require(base<=d.size() && length<=d.size()-base,"Partition outside disk");
    }
    Bytes read(uint64_t offset,size_t count) const {
        require(offset<=length && count<=length-offset,"Read outside partition");
        return disk.read(add(base,offset),count);
    }
    const Disk& disk;
    uint64_t base,length;
};
