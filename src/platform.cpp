// Сведения о работающей ОС: идентификация устройства, точки подключения, квоты и
// параметры драйвера NTFS. На образах эти данные недоступны, а не считаются нулевыми.
#include "platform.hpp"
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#ifdef _WIN32
#include <windows.h>
#include <winioctl.h>
#else
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#endif

namespace {
std::string exact(uint64_t n) { return std::to_string(n)+" bytes ("+humanBytes(n)+")"; }
#ifdef _WIN32
class Handle {
public:
    explicit Handle(HANDLE h):value(h) {}
    ~Handle() { if(value!=INVALID_HANDLE_VALUE) CloseHandle(value); }
    Handle(const Handle&)=delete; Handle& operator=(const Handle&)=delete;
    HANDLE value;
};
HANDLE native(const Disk& d) { return reinterpret_cast<HANDLE>(d.nativeHandle()); }
std::string utf8(const wchar_t* value) {
    int size=WideCharToMultiByte(CP_UTF8,0,value,-1,nullptr,0,nullptr,nullptr);
    require(size>0,"Cannot encode Windows volume name"); std::string out(static_cast<size_t>(size),'\0');
    WideCharToMultiByte(CP_UTF8,0,value,-1,out.data(),size,nullptr,nullptr); out.pop_back(); return out;
}
unsigned diskNumber(const Disk& d) {
    STORAGE_DEVICE_NUMBER n{}; DWORD got=0;
    require(DeviceIoControl(native(d),IOCTL_STORAGE_GET_DEVICE_NUMBER,nullptr,0,&n,sizeof(n),&got,nullptr)!=0,"Cannot get physical disk number");
    require(got>=sizeof(n),"Truncated disk identity"); return n.DeviceNumber;
}
Bytes ioctlBytes(HANDLE h,DWORD code,size_t initial=4096) {
    for(size_t size=initial;size<=4*1024*1024;size*=2) {
        Bytes out(size); DWORD got=0;
        if(DeviceIoControl(h,code,nullptr,0,out.data(),static_cast<DWORD>(out.size()),&got,nullptr)) {
            require(got<=out.size(),"Invalid IOCTL response length"); out.resize(got); return out;
        }
        DWORD error=GetLastError();
        require(error==ERROR_MORE_DATA || error==ERROR_INSUFFICIENT_BUFFER,"Windows query failed (error "+std::to_string(error)+")");
    }
    throw std::runtime_error("Windows response exceeds 4 MiB");
}
template<class T> T structure(const Bytes& b,size_t offset=0) {
    require(offset<=b.size() && sizeof(T)<=b.size()-offset,"Truncated Windows structure");
    T out{}; std::memcpy(&out,b.data()+offset,sizeof(T)); return out;
}
void volumeProperties(const std::wstring& path,HANDLE handle,OsVolume& v) {
    auto& rows=v.fields;
    rows.push_back({"OS volume path",utf8(path.c_str())});
    DWORD needed=0; GetVolumePathNamesForVolumeNameW(path.c_str(),nullptr,0,&needed);
    if(needed && needed<=1024*1024) {
        std::vector<wchar_t> paths(needed);
        if(GetVolumePathNamesForVolumeNameW(path.c_str(),paths.data(),needed,&needed)) {
            bool any=false;
            for(size_t pos=0;pos<paths.size() && paths[pos];) {
                size_t end=pos; while(end<paths.size() && paths[end]) ++end;
                require(end<paths.size(),"Truncated mount paths");
                rows.push_back({"Mount point",utf8(paths.data()+pos)}); any=true; pos=end+1;
            }
            if(!any) rows.push_back({"Mount point","<none; volume has no drive letter>"});
        }
    }
    wchar_t label[261]{},fs[261]{}; DWORD serial=0,maxName=0,flags=0;
    if(GetVolumeInformationW(path.c_str(),label,261,&serial,&maxName,&flags,fs,261)) {
        rows.push_back({"OS filesystem",utf8(fs)}); rows.push_back({"OS volume label",label[0]?utf8(label):"<not set>"});
        rows.push_back({"OS volume serial (32 bit)",hex(serial,8)});
        rows.push_back({"OS maximum name component",std::to_string(maxName)});
        rows.push_back({"OS filesystem capability flags","0x"+hex(flags,8)});
        const std::pair<DWORD,const char*> caps[]={
            {FILE_PERSISTENT_ACLS,"ACL"},{FILE_FILE_COMPRESSION,"Compression"},{FILE_SUPPORTS_ENCRYPTION,"EFS"},
            {FILE_SUPPORTS_SPARSE_FILES,"Sparse files"},{FILE_SUPPORTS_HARD_LINKS,"Hard links"},
            {FILE_SUPPORTS_REPARSE_POINTS,"Reparse points"},{FILE_NAMED_STREAMS,"Named streams"},
            {FILE_VOLUME_QUOTAS,"Quotas"},{FILE_UNICODE_ON_DISK,"Unicode names"},{FILE_CASE_PRESERVED_NAMES,"Case preservation"}};
        for(const auto& cap:caps) rows.push_back({std::string("Driver supports ")+cap.second,(flags&cap.first)?"yes":"not reported"});
    } else rows.push_back({"OS filesystem properties","unavailable (Windows error "+std::to_string(GetLastError())+")"});
    ULARGE_INTEGER available{},total{},free{};
    if(GetDiskFreeSpaceExW(path.c_str(),&available,&total,&free)) {
        rows.push_back({"OS free space",exact(free.QuadPart)});
        rows.push_back({"OS space available to current user",exact(available.QuadPart)});
        rows.push_back({"OS capacity available to current user",exact(total.QuadPart)});
    }
    if(std::wstring(fs)==L"NTFS") {
        try {
            auto data=ioctlBytes(handle,FSCTL_GET_NTFS_VOLUME_DATA);
            auto n=structure<NTFS_VOLUME_DATA_BUFFER>(data);
            require(n.TotalClusters.QuadPart>=0 && n.FreeClusters.QuadPart>=0 && n.FreeClusters.QuadPart<=n.TotalClusters.QuadPart &&
                n.TotalReserved.QuadPart>=0 && n.MftValidDataLength.QuadPart>=0 && n.MftZoneStart.QuadPart>=0 && n.MftZoneEnd.QuadPart>=n.MftZoneStart.QuadPart,
                "Invalid NTFS runtime counters");
            rows.push_back({"OS NTFS total clusters",std::to_string(n.TotalClusters.QuadPart)});
            rows.push_back({"OS NTFS free clusters",std::to_string(n.FreeClusters.QuadPart)});
            rows.push_back({"OS NTFS used clusters",std::to_string(n.TotalClusters.QuadPart-n.FreeClusters.QuadPart)});
            rows.push_back({"OS NTFS cluster capacity",exact(mul(static_cast<uint64_t>(n.TotalClusters.QuadPart),n.BytesPerCluster))});
            rows.push_back({"OS reserved clusters",std::to_string(n.TotalReserved.QuadPart)});
            rows.push_back({"OS MFT valid data length",exact(static_cast<uint64_t>(n.MftValidDataLength.QuadPart))});
            rows.push_back({"OS MFT zone start LCN",std::to_string(n.MftZoneStart.QuadPart)});
            rows.push_back({"OS MFT zone end LCN",std::to_string(n.MftZoneEnd.QuadPart)});
            if(data.size()>=sizeof(n)+8 && le(data,sizeof(n),4)>=8)
                rows.push_back({"OS NTFS version",std::to_string(le(data,sizeof(n)+4,2))+"."+std::to_string(le(data,sizeof(n)+6,2))});
        } catch(const std::exception& e) { rows.push_back({"OS NTFS runtime data",std::string("unavailable: ")+e.what()}); }
    }
}
#else
std::filesystem::path sysPath(const Disk& d) {
    struct stat st{}; require(fstat(static_cast<int>(d.nativeHandle()),&st)==0 && S_ISBLK(st.st_mode),"Expected a block device");
    return std::filesystem::canonical("/sys/dev/block/"+std::to_string(major(st.st_rdev))+":"+std::to_string(minor(st.st_rdev)));
}
std::string textFile(const std::filesystem::path& p) {
    std::ifstream in(p); std::string value; std::getline(in,value);
    while(!value.empty() && (value.back()==' ' || value.back()=='\r' || value.back()=='\t')) value.pop_back();
    size_t start=value.find_first_not_of(" \t"); return start==std::string::npos?"":value.substr(start);
}
uint64_t sysNumber(const std::filesystem::path& p) {
    auto text=textFile(p); require(!text.empty() && std::all_of(text.begin(),text.end(),[](char c){return c>='0' && c<='9';}),"Invalid/missing sysfs number");
    return std::stoull(text);
}
std::vector<std::filesystem::path> childPartitions(const Disk& d) {
    std::vector<std::filesystem::path> out;
    for(const auto& e:std::filesystem::directory_iterator(sysPath(d)))
        if(std::filesystem::exists(e.path()/"partition")) out.push_back(e.path());
    return out;
}
std::string unescapeMount(const std::string& in) {
    std::string out;
    for(size_t i=0;i<in.size();++i) {
        if(in[i]=='\\' && i+3<in.size() && in[i+1]>='0' && in[i+1]<='7' && in[i+2]>='0' && in[i+2]<='7' && in[i+3]>='0' && in[i+3]<='7') {
            out+=static_cast<char>((in[i+1]-'0')*64+(in[i+2]-'0')*8+in[i+3]-'0'); i+=3;
        } else out+=in[i];
    }
    return out;
}
#endif
}
DeviceDetails deviceDetails(const Disk& d) {
    DeviceDetails out; if(!d.isDevice()) return out;
#ifdef _WIN32
    STORAGE_PROPERTY_QUERY q{}; q.PropertyId=StorageDeviceProperty; q.QueryType=PropertyStandardQuery;
    Bytes bytes(4096); DWORD got=0;
    if(!DeviceIoControl(native(d),IOCTL_STORAGE_QUERY_PROPERTY,&q,sizeof(q),bytes.data(),static_cast<DWORD>(bytes.size()),&got,nullptr)) return out;
    if(got<sizeof(STORAGE_DEVICE_DESCRIPTOR)) return out;
    auto header=structure<STORAGE_DEVICE_DESCRIPTOR>(bytes);
    if(header.Size>bytes.size() && header.Size<=1024*1024) {
        bytes.resize(header.Size);
        if(!DeviceIoControl(native(d),IOCTL_STORAGE_QUERY_PROPERTY,&q,sizeof(q),bytes.data(),static_cast<DWORD>(bytes.size()),&got,nullptr)) return out;
    }
    if(got>bytes.size() || got<sizeof(STORAGE_DEVICE_DESCRIPTOR)) return out;
    bytes.resize(got); auto desc=structure<STORAGE_DEVICE_DESCRIPTOR>(bytes);
    auto field=[&](DWORD p) { return p>0 && p<bytes.size()?cleanText(bytes,p,bytes.size()-p):std::string{}; };
    auto vendor=field(desc.VendorIdOffset),product=field(desc.ProductIdOffset);
    out.model=vendor+(vendor.empty() || product.empty()?"":" ")+product;
    out.serial=field(desc.SerialNumberOffset); out.removable=desc.RemovableMedia!=FALSE;
#else
    auto p=sysPath(d); auto vendor=textFile(p/"device/vendor"),model=textFile(p/"device/model");
    out.model=vendor+(vendor.empty() || model.empty()?"":" ")+model;
    out.serial=textFile(p/"device/serial"); if(out.serial.empty()) out.serial=textFile(p/"serial");
    auto removable=textFile(p/"removable"); if(removable=="0" || removable=="1") out.removable=removable=="1";
#endif
    return out;
}
void printDeviceDetails(const Disk& d) {
    if(!d.isDevice()) return;
    auto info=deviceDetails(d);
    std::cout<<"Model: "<<(info.model.empty()?"unavailable":info.model)<<"\nHardware serial: "<<(info.serial.empty()?"unavailable":info.serial)
      <<"\nRemovable: "<<(info.removable?(*info.removable?"yes":"no"):"unavailable")<<'\n';
}
std::vector<OsVolume> osVolumes(const Disk& d) {
    std::vector<OsVolume> out; if(!d.isDevice()) return out;
#ifdef _WIN32
    unsigned disk=diskNumber(d); wchar_t name[1024]{};
    HANDLE search=FindFirstVolumeW(name,1024);
    require(search!=INVALID_HANDLE_VALUE,"Cannot enumerate Windows volumes");
    struct SearchCloser { HANDLE value; ~SearchCloser(){FindVolumeClose(value);} } closer{search};
    do {
        std::wstring path(name),openPath=path; if(!openPath.empty() && openPath.back()==L'\\') openPath.pop_back();
        Handle h(CreateFileW(openPath.c_str(),0,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,0,nullptr));
        if(h.value==INVALID_HANDLE_VALUE) continue;
        try {
            auto data=ioctlBytes(h.value,IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS);
            size_t start=offsetof(VOLUME_DISK_EXTENTS,Extents); auto header=structure<DWORD>(data);
            if(header!=1 || data.size()<start+sizeof(DISK_EXTENT)) continue;
            auto extent=structure<DISK_EXTENT>(data,start);
            if(extent.DiskNumber!=disk || extent.StartingOffset.QuadPart<0 || extent.ExtentLength.QuadPart<=0) continue;
            OsVolume v; v.offset=static_cast<uint64_t>(extent.StartingOffset.QuadPart); v.length=static_cast<uint64_t>(extent.ExtentLength.QuadPart);
            // FSCTL_GET_NTFS_VOLUME_DATA требует право чтения тома; обычные свойства — нет.
            Handle readable(CreateFileW(openPath.c_str(),GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,0,nullptr));
            volumeProperties(path,readable.value==INVALID_HANDLE_VALUE?h.value:readable.value,v); out.push_back(std::move(v));
        } catch(const std::exception&) { /* Недоступный/составной том не сопоставляем приблизительно. */ }
    } while(FindNextVolumeW(search,name,1024));
    require(GetLastError()==ERROR_NO_MORE_FILES,"Windows volume enumeration interrupted");
#else
    auto children=childPartitions(d);
    std::ifstream mountinfo("/proc/self/mountinfo"); require(mountinfo.good(),"Cannot read mountinfo"); std::string line;
    while(std::getline(mountinfo,line)) {
        std::istringstream row(line); std::string id,parent,dev,root,mount,options,word,fs,source;
        if(!(row>>id>>parent>>dev>>root>>mount>>options)) continue;
        while(row>>word && word!="-") {}
        if(!(row>>fs>>source)) continue;
        for(const auto& child:children) if(textFile(child/"dev")==dev) {
            OsVolume v; v.offset=mul(sysNumber(child/"start"),512); v.length=mul(sysNumber(child/"size"),512);
            auto target=unescapeMount(mount);
            v.fields={{"OS partition device","/dev/"+child.filename().string()},{"Mount point",target},
                      {"OS filesystem",fs},{"OS mount options",options},{"OS volume ID",dev}};
            struct statvfs st{};
            if(statvfs(target.c_str(),&st)==0) {
                uint64_t unit=st.f_frsize?st.f_frsize:st.f_bsize;
                v.fields.push_back({"OS capacity",exact(mul(st.f_blocks,unit))});
                v.fields.push_back({"OS free space",exact(mul(st.f_bfree,unit))});
                v.fields.push_back({"OS space available to current user",exact(mul(st.f_bavail,unit))});
                v.fields.push_back({"OS maximum name component",std::to_string(st.f_namemax)});
            }
            v.fields.push_back({"Driver capability flags / MFT reservation zone","not exposed by Linux statvfs; format properties are shown separately"});
            out.push_back(std::move(v));
        }
    }
#endif
    return out;
}
void printOsVolumes(const Disk& d,const Partition& p,const std::vector<OsVolume>& volumes) {
    if(!d.isDevice()) { std::cout<<"  OS volume mapping: not applicable to a disk image\n"; return; }
    bool found=false; uint64_t offset=mul(p.first,d.sector()),length=mul(p.sectors,d.sector());
    for(const auto& v:volumes) if(v.offset==offset && v.length<=length && v.length>0) {
        found=true; for(const auto& field:v.fields) std::cout<<"  "<<field.first<<": "<<field.second<<'\n';
    }
    if(!found) std::cout<<"  OS volume mapping: no associated accessible volume/mount point\n";
}
void verifySystemLayout(const Disk& d,const std::vector<Partition>& raw,const LayoutInfo& layout) {
    require(d.isDevice(),"verify requires a physical/block device; OS has no partition table for an ordinary image");
    std::vector<OsPartition> os;
#ifdef _WIN32
    auto data=ioctlBytes(native(d),IOCTL_DISK_GET_DRIVE_LAYOUT_EX);
    auto header=structure<DRIVE_LAYOUT_INFORMATION_EX>(data);
    size_t base=offsetof(DRIVE_LAYOUT_INFORMATION_EX,PartitionEntry);
    require(header.PartitionCount<=(data.size()-base)/sizeof(PARTITION_INFORMATION_EX),"Invalid OS layout count");
    for(DWORD i=0;i<header.PartitionCount;++i) {
        auto entry=structure<PARTITION_INFORMATION_EX>(data,base+static_cast<size_t>(i)*sizeof(PARTITION_INFORMATION_EX));
        if(!entry.PartitionNumber || !entry.PartitionLength.QuadPart) continue;
        require(entry.StartingOffset.QuadPart>=0 && entry.PartitionLength.QuadPart>0,"Invalid OS partition geometry");
        os.push_back({entry.PartitionNumber,static_cast<uint64_t>(entry.StartingOffset.QuadPart),static_cast<uint64_t>(entry.PartitionLength.QuadPart)});
    }
#else
    for(const auto& child:childPartitions(d)) {
        auto number=sysNumber(child/"partition"); require(number<=UINT32_MAX,"OS partition number out of range");
        os.push_back({static_cast<unsigned>(number),mul(sysNumber(child/"start"),512),mul(sysNumber(child/"size"),512)});
    }
#endif
    unsigned failed=0;
    for(const auto& p:raw) {
        auto entry=std::find_if(os.begin(),os.end(),[&](const auto& x){return x.number==p.number;});
        bool equal=entry!=os.end() && entry->offset==mul(p.first,d.sector()) && entry->length==mul(p.sectors,d.sector());
        std::cout<<"Partition "<<p.number<<": "<<(equal?"MATCH":"MISMATCH / absent in OS")<<'\n'; if(!equal) ++failed;
    }
    for(const auto& p:os) {
        bool known=std::any_of(raw.begin(),raw.end(),[&](const auto& x){return p.number==x.number;}) ||
                   std::any_of(layout.containers.begin(),layout.containers.end(),[&](const auto& x){return p.number==x.number;});
        if(!known) { ++failed; std::cout<<"OS-only partition "<<p.number<<'\n'; }
    }
    require(!failed,"Raw partition table and OS layout disagree (the OS cache may be stale)");
    std::cout<<"Verification: all data partitions match OS offsets and sizes\n";
}
