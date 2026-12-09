// Доступ к образам/устройствам и преобразование двоичных полей для вывода.
#include "disk.hpp"
#include "platform.hpp"
#include <algorithm>
#include <iomanip>
#include <sstream>
#include <iostream>
#include <cstring>
#include <memory>
#include <filesystem>
#ifdef _WIN32
#include <windows.h>
#include <winioctl.h>
#include <malloc.h>
#else
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <linux/fs.h>
#include <sys/file.h>
#include <cerrno>
#endif
uint32_t crc32(const Bytes& b) {
    // Отражённый полином CRC-32/IEEE; финальное инвертирование обязательно для GPT.
    uint32_t c=0xffffffffU;
    for(auto x:b) { c^=x; for(int i=0;i<8;++i) c=(c>>1)^((c&1)?0xedb88320U:0U); }
    return ~c;
}
std::string hex(uint64_t v,int width) {
    std::ostringstream s; s<<std::hex<<std::uppercase<<std::setfill('0')<<std::setw(width)<<v; return s.str();
}
std::string humanBytes(uint64_t bytes) {
    const char* units[]={"B","KiB","MiB","GiB","TiB","PiB","EiB"};
    double value=static_cast<double>(bytes); size_t unit=0;
    while(value>=1024 && unit<6) { value/=1024; ++unit; }
    std::ostringstream out; out<<std::fixed<<std::setprecision(unit?2:0)<<value<<' '<<units[unit]; return out.str();
}
// Метка ext4 — массив байтов: сохраняем корректный UTF-8, экранируем повреждённые
// последовательности и заменяем управляющие символы, чтобы не портить вывод терминала.
std::string cleanText(const Bytes& b,size_t p,size_t n) {
    require(p<=b.size() && n<=b.size()-p,"Truncated text"); std::string s;
    for(size_t i=0;i<n && b[p+i];) {
        auto c=b[p+i];
        if(c<128) { s+=(c<32 || c==127)?'?':static_cast<char>(c); ++i; continue; }
        size_t length=c>=0xc2 && c<=0xdf?2U:(c>=0xe0 && c<=0xef?3U:(c>=0xf0 && c<=0xf4?4U:0U));
        uint32_t code=length ? (c & ((1U<<(7-length))-1)) : 0;
        bool valid=length>0 && length<=n-i;
        if(valid) for(size_t j=1;j<length;++j) {
            auto next=b[p+i+j]; if((next&0xc0)!=0x80) valid=false;
            code=(code<<6)|(next&63);
        }
        if(valid) valid=code>=(length==2?0x80U:(length==3?0x800U:0x10000U)) && code<=0x10ffff && !(code>=0xd800 && code<=0xdfff);
        if(!valid) { s+="\\x"+hex(c,2); ++i; }
        else if(code>=0x80 && code<0xa0) { s+='?'; i+=length; }
        else { for(size_t j=0;j<length;++j) s+=static_cast<char>(b[p+i+j]); i+=length; }
    }
    return s;
}
// GPT и NTFS хранят имена в UTF-16LE; units — число 16-битных кодовых единиц.
std::string utf16(const Bytes& b,size_t p,size_t units) {
    require(p<=b.size() && units<=(b.size()-p)/2,"Truncated UTF-16"); std::string s;
    for(size_t i=0;i<units;++i) {
        uint32_t c=static_cast<uint32_t>(le(b,p+i*2,2)); if(!c) break;
        if(c>=0xd800 && c<=0xdbff) {
            // Суррогатная пара кодирует символ за пределами U+FFFF; дефект заменяем U+FFFD.
            uint32_t low=i+1<units?static_cast<uint32_t>(le(b,p+(i+1)*2,2)):0;
            if(low>=0xdc00 && low<=0xdfff) { c=0x10000+((c-0xd800)<<10)+(low-0xdc00); ++i; } else c=0xfffd;
        } else if(c>=0xdc00 && c<=0xdfff) c=0xfffd;
        if(c<32 || c==127 || (c>=0x80 && c<0xa0)) c='?';
        if(c<0x80) s+=static_cast<char>(c);
        else if(c<0x800) { s+=static_cast<char>(0xc0|(c>>6)); s+=static_cast<char>(0x80|(c&63)); }
        else if(c<0x10000) { s+=static_cast<char>(0xe0|(c>>12)); s+=static_cast<char>(0x80|((c>>6)&63)); s+=static_cast<char>(0x80|(c&63)); }
        else { s+=static_cast<char>(0xf0|(c>>18)); s+=static_cast<char>(0x80|((c>>12)&63)); s+=static_cast<char>(0x80|((c>>6)&63)); s+=static_cast<char>(0x80|(c&63)); }
    } return s;
}
std::string guid(const Bytes& b,size_t p) {
    // В GPT первые три поля GUID little-endian, остальные восемь байтов идут по порядку.
    std::string s=hex(le(b,p,4),8)+"-"+hex(le(b,p+4,2),4)+"-"+hex(le(b,p+6,2),4)+"-";
    for(size_t i=8;i<16;++i) { if(i==10) s+='-'; s+=hex(le(b,p+i,1),2); } return s;
}
#ifdef _WIN32
static std::wstring wide(const std::string& s) {
    // Внутренние строки программы UTF-8, а Windows API с суффиксом W ожидает UTF-16.
    int n=MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,s.c_str(),-1,nullptr,0);
    require(n>0,"Invalid UTF-8 path"); std::wstring w(static_cast<size_t>(n),L'\0');
    MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,s.c_str(),-1,w.data(),n); w.pop_back(); return w;
}
static std::string osError(const char* s,bool device=false) {
    // Забираем код сразу после неудачного API-вызова, до других обращений к Windows.
    DWORD code=GetLastError();
    std::string message=std::string(s)+" (Windows error "+std::to_string(code)+")";
    if(device && (code==ERROR_ACCESS_DENIED || code==ERROR_PRIVILEGE_NOT_HELD))
        message+=". Access to a physical disk requires an elevated terminal: run PowerShell as administrator";
    if(code==ERROR_FILE_NOT_FOUND || code==ERROR_PATH_NOT_FOUND)
        message+=". Source not found; use 'diskinfo list' to find device paths";
    return message;
}
#endif
Disk::Disk(const std::string& path,uint32_t overrideSector,bool writable):writable_(writable),path_(path) {
    // Для образа размер сектора задаётся пользователем; устройство сообщает его само.
    require(!overrideSector || (power2(overrideSector) && overrideSector>=512 && overrideSector<=65536),"Sector size must be a power of two, 512..65536");
#ifdef _WIN32
    device_=path.rfind("\\\\.\\",0)==0;
    // GENERIC_READ запрещает запись; FILE_SHARE_WRITE лишь разрешает другим процессам
    // продолжать работу с диском. NO_BUFFERING требует выравнивания в Disk::read.
    handle_=CreateFileW(wide(path).c_str(),GENERIC_READ|(writable?GENERIC_WRITE:0),
                        writable?FILE_SHARE_READ:(FILE_SHARE_READ|FILE_SHARE_WRITE),nullptr,OPEN_EXISTING,
                        device_?FILE_FLAG_NO_BUFFERING:FILE_ATTRIBUTE_NORMAL,nullptr);
    if(handle_==INVALID_HANDLE_VALUE) throw std::runtime_error(osError("Cannot open source",device_));
    try {
        if(device_) {
            GET_LENGTH_INFORMATION len{}; DWORD returned=0;
            if(!DeviceIoControl(handle_,IOCTL_DISK_GET_LENGTH_INFO,nullptr,0,&len,sizeof(len),&returned,nullptr))
                throw std::runtime_error(osError("Cannot get disk length",true));
            require(len.Length.QuadPart>0,"Invalid disk length"); size_=static_cast<uint64_t>(len.Length.QuadPart);
            DISK_GEOMETRY g{};
            if(!DeviceIoControl(handle_,IOCTL_DISK_GET_DRIVE_GEOMETRY,nullptr,0,&g,sizeof(g),&returned,nullptr))
                throw std::runtime_error(osError("Cannot get sector size",true));
            sector_=g.BytesPerSector;
            // Геометрия даёт логический сектор. Дополнительный необязательный запрос
            // различает 512e (логический 512, физический 4096) и 4Kn.
            STORAGE_PROPERTY_QUERY query{};
            query.PropertyId=StorageAccessAlignmentProperty; query.QueryType=PropertyStandardQuery;
            STORAGE_ACCESS_ALIGNMENT_DESCRIPTOR alignment{};
            if(DeviceIoControl(handle_,IOCTL_STORAGE_QUERY_PROPERTY,&query,sizeof(query),&alignment,sizeof(alignment),&returned,nullptr)
               && returned>=sizeof(alignment) && alignment.Size>=sizeof(alignment)) {
                if(power2(alignment.BytesPerLogicalSector) && alignment.BytesPerLogicalSector>=512 && alignment.BytesPerLogicalSector<=65536)
                    sector_=alignment.BytesPerLogicalSector;
                if(power2(alignment.BytesPerPhysicalSector) && alignment.BytesPerPhysicalSector>=sector_ && alignment.BytesPerPhysicalSector<=1024*1024)
                    physicalSector_=alignment.BytesPerPhysicalSector;
            }
        } else {
            LARGE_INTEGER len{};
            if(!GetFileSizeEx(handle_,&len)) throw std::runtime_error(osError("Cannot get file length"));
            require(len.QuadPart>=0,"Invalid file length"); size_=static_cast<uint64_t>(len.QuadPart);
        }
        if(overrideSector) { require(!device_ || overrideSector==sector_,"Sector override differs from device"); sector_=overrideSector; }
        require(power2(sector_) && sector_>=512 && sector_<=65536,"Unsupported sector size");
    // При исключении из конструктора деструктор не вызывается: закрываем HANDLE здесь.
    } catch(...) { CloseHandle(handle_); throw; }
#else
    // В Linux и образ, и /dev/sdX открываются одним API; тип уточняется через fstat.
    // O_EXCL получает исключительное владение блочным устройством; O_NOFOLLOW
    // запрещает подменять назначение восстановления символической ссылкой.
    fd_=open(path.c_str(),(writable?(O_RDWR|O_EXCL|O_NOFOLLOW):O_RDONLY)|O_CLOEXEC);
    if(fd_<0) {
        int code=errno;
        std::string message=std::string("Cannot open source: ")+std::strerror(code);
        if(code==EACCES || code==EPERM) message+=". For a physical disk, run with sudo/root or grant read access to the device";
        throw std::runtime_error(message);
    }
    try {
        struct stat st{}; require(fstat(fd_,&st)==0,"Cannot stat source"); device_=S_ISBLK(st.st_mode);
        if(writable && !device_) require(flock(fd_,LOCK_EX|LOCK_NB)==0,"Image is locked by another process");
        if(device_) {
            // BLKSSZGET — логический сектор, BLKGETSIZE64 — размер в байтах,
            // BLKPBSZGET — необязательный физический размер сектора.
            int s=0; require(ioctl(fd_,BLKSSZGET,&s)==0,"Cannot get device sector size"); sector_=static_cast<uint32_t>(s);
            require(ioctl(fd_,BLKGETSIZE64,&size_)==0,"Cannot get device length");
            int physical=0;
            if(ioctl(fd_,BLKPBSZGET,&physical)==0 && physical>0 && power2(static_cast<uint64_t>(physical))
               && static_cast<uint32_t>(physical)>=sector_ && physical<=1024*1024)
                physicalSector_=static_cast<uint32_t>(physical);
        } else { require(S_ISREG(st.st_mode) && st.st_size>=0,"Expected regular file or block device"); size_=static_cast<uint64_t>(st.st_size); }
        if(overrideSector) { require(!device_ || overrideSector==sector_,"Sector override differs from device"); sector_=overrideSector; }
        require(power2(sector_) && sector_>=512 && sector_<=65536,"Unsupported sector size");
    } catch(...) { close(fd_); throw; }
#endif
}
Disk::Disk(uint64_t bytes,uint32_t sector,std::vector<DiskRange> ranges)
    :size_(bytes),sector_(sector),memory_(true),path_("<layout backup>"),ranges_(std::move(ranges)) {
    require(power2(sector_) && sector_>=512 && sector_<=65536,"Invalid backup sector size");
    std::sort(ranges_.begin(),ranges_.end(),[](const auto& a,const auto& b){return a.offset<b.offset;});
    uint64_t end=0;
    for(const auto& r:ranges_) {
        require(!r.data.empty() && r.offset>=end && r.offset<=size_ && r.data.size()<=size_-r.offset,"Invalid backup ranges");
        end=add(r.offset,r.data.size());
    }
}
intptr_t Disk::nativeHandle() const {
#ifdef _WIN32
    return reinterpret_cast<intptr_t>(handle_);
#else
    return fd_;
#endif
}
std::string Disk::identity() const {
    require(!memory_,"A memory snapshot has no device identity");
#ifdef _WIN32
    if(device_) {
        STORAGE_DEVICE_NUMBER id{}; DWORD got=0;
        if(!DeviceIoControl(handle_,IOCTL_STORAGE_GET_DEVICE_NUMBER,nullptr,0,&id,sizeof(id),&got,nullptr))
            throw std::runtime_error(osError("Cannot identify disk",true));
        return "win-disk:"+std::to_string(id.DeviceNumber);
    }
    BY_HANDLE_FILE_INFORMATION info{};
    if(!GetFileInformationByHandle(handle_,&info)) throw std::runtime_error(osError("Cannot identify image"));
    return "win-file:"+std::to_string(info.dwVolumeSerialNumber)+":"+
        hex((uint64_t(info.nFileIndexHigh)<<32)|info.nFileIndexLow);
#else
    struct stat info{}; require(fstat(fd_,&info)==0,"Cannot identify source");
    return device_?"linux-block:"+std::to_string(info.st_rdev):
        "linux-file:"+std::to_string(info.st_dev)+":"+std::to_string(info.st_ino);
#endif
}
void Disk::guardRestore() const {
    require(writable_,"Source was opened read-only");
    if(!device_) return;
#ifdef _WIN32
    // Этот WinAPI IOCTL отсутствует в части версий заголовков MinGW; wire-структура
    // из документации Windows содержит два DWORD и одно 64-битное поле Attributes.
    struct DiskAttributes { DWORD Version; DWORD Reserved; DWORDLONG Attributes; } attrs{};
    DWORD got=0; constexpr DWORD getAttributes=CTL_CODE(IOCTL_DISK_BASE,0x003c,METHOD_BUFFERED,FILE_ANY_ACCESS);
    if(!DeviceIoControl(handle_,getAttributes,nullptr,0,&attrs,sizeof(attrs),&got,nullptr))
        throw std::runtime_error(osError("Cannot verify offline disk state",true));
    require(got>=sizeof(attrs) && attrs.Version>=sizeof(attrs),"Truncated disk attributes");
    require((attrs.Attributes&1ULL)!=0,"Physical restore requires an offline disk; online/system disks are refused");
    require((attrs.Attributes&2ULL)==0,"Disk is read-only");
#else
    // open(O_EXCL) уже отказал бы для занятого блочного устройства, включая разделы.
    int readonly=1; require(ioctl(fd_,BLKROGET,&readonly)==0 && readonly==0,"Block device is read-only or its state is unavailable");
#endif
}
Disk::~Disk() {
#ifdef _WIN32
    if(handle_ && handle_!=INVALID_HANDLE_VALUE) CloseHandle(handle_);
#else
    if(fd_>=0) close(fd_);
#endif
}
void Disk::rawRead(uint64_t offset,uint8_t* buffer,size_t count) const {
    require(offset<=INT64_MAX,"Offset exceeds OS limit");
#ifdef _WIN32
    LARGE_INTEGER pos{}; pos.QuadPart=static_cast<LONGLONG>(offset);
    if(!SetFilePointerEx(handle_,pos,nullptr,FILE_BEGIN)) throw std::runtime_error(osError("Seek failed",device_));
#endif
    size_t done=0;
    // Системное чтение может вернуть меньше запрошенного: продолжаем с места остановки.
    while(done<count) {
        size_t chunk=std::min<size_t>(count-done,1024*1024);
#ifdef _WIN32
        DWORD n=0;
        if(!ReadFile(handle_,buffer+done,static_cast<DWORD>(chunk),&n,nullptr))
            throw std::runtime_error(osError("Read failed",device_));
#else
        require(add(offset,done)<=INT64_MAX,"Offset exceeds OS limit");
        auto n=pread(fd_,buffer+done,chunk,static_cast<off_t>(offset+done));
        // Сигнал прервал вызов до чтения: повторяем тот же диапазон.
        if(n<0 && errno==EINTR) continue;
        if(n<0) throw std::runtime_error(std::string("Read failed: ")+std::strerror(errno));
#endif
        require(n>0,"Unexpected end of source"); done+=static_cast<size_t>(n);
#ifdef _WIN32
        require(!device_ || done==count || (static_cast<size_t>(n)%std::max<uint32_t>(sector_,physicalSector_?physicalSector_:4096U)==0),
                "Device returned an unaligned partial read");
#endif
    }
}
Bytes Disk::read(uint64_t offset,size_t count) const {
    // Ограничиваем выделение памяти и не допускаем выхода за физический конец источника.
    require(count<=64*1024*1024,"Read exceeds 64 MiB limit");
    require(offset<=size_ && count<=size_-offset,"Read outside source"); if(!count) return {};
    if(memory_) {
        Bytes out; out.reserve(count);
        while(count) {
            const DiskRange* found=nullptr;
            for(const auto& r:ranges_) if(offset>=r.offset && offset-r.offset<r.data.size()) { found=&r; break; }
            require(found!=nullptr,"Backup does not contain a required metadata sector");
            size_t inside=static_cast<size_t>(offset-found->offset),n=std::min(count,found->data.size()-inside);
            out.insert(out.end(),found->data.begin()+static_cast<ptrdiff_t>(inside),found->data.begin()+static_cast<ptrdiff_t>(inside+n));
            count-=n; offset=add(offset,n);
        }
        return out;
    }
    if(!device_) { Bytes b(count); rawRead(offset,b.data(),count); return b; }
    // Округляем начало вниз, конец вверх до секторов. Анализатор получит только свой
    // диапазон: например, поле из 8 байтов можно читать и с устройства с сектором 4096.
    uint64_t first=offset-offset%sector_,end=add(offset,count),aligned=mul(add(end,sector_-1)/sector_,sector_);
    require(aligned<=size_,"Unaligned device end");
#ifdef _WIN32
    // Для Windows требуется выравнивание не только смещения, но и адреса буфера.
    size_t bytes=static_cast<size_t>(aligned-first);
    size_t alignment=std::max<uint32_t>(sector_,physicalSector_?physicalSector_:4096U);
    // unique_ptr с собственным deleter освободит буфер и при ошибке чтения.
    std::unique_ptr<void,decltype(&_aligned_free)> storage(_aligned_malloc(bytes,alignment),&_aligned_free);
    require(storage!=nullptr,"Cannot allocate aligned device buffer");
    auto buffer=static_cast<uint8_t*>(storage.get()); rawRead(first,buffer,bytes);
    auto start=buffer+static_cast<size_t>(offset-first); return Bytes(start,start+count);
#else
    Bytes b(static_cast<size_t>(aligned-first)); rawRead(first,b.data(),b.size());
    auto start=b.begin()+static_cast<ptrdiff_t>(offset-first); return Bytes(start,start+static_cast<ptrdiff_t>(count));
#endif
}
void Disk::write(uint64_t offset,const Bytes& data) {
    guardRestore();
    require(!data.empty() && data.size()<=64*1024*1024 && offset<=size_ && data.size()<=size_-offset,"Invalid write bounds");
    require(offset%sector_==0 && data.size()%sector_==0,"Restore writes must cover complete logical sectors");
#ifdef _WIN32
    size_t alignment=std::max<uint32_t>(sector_,physicalSector_?physicalSector_:4096U);
    std::unique_ptr<void,decltype(&_aligned_free)> storage(_aligned_malloc(data.size(),alignment),&_aligned_free);
    require(storage!=nullptr,"Cannot allocate aligned write buffer"); std::memcpy(storage.get(),data.data(),data.size());
    LARGE_INTEGER pos{}; require(offset<=INT64_MAX,"Offset exceeds OS limit"); pos.QuadPart=static_cast<LONGLONG>(offset);
    if(!SetFilePointerEx(handle_,pos,nullptr,FILE_BEGIN)) throw std::runtime_error(osError("Restore seek failed",device_));
    DWORD n=0;
    if(!WriteFile(handle_,storage.get(),static_cast<DWORD>(data.size()),&n,nullptr)) throw std::runtime_error(osError("Restore write failed",device_));
    require(n==data.size(),"Incomplete restore write");
#else
    size_t done=0;
    while(done<data.size()) {
        require(add(offset,done)<=INT64_MAX,"Offset exceeds OS limit");
        auto n=pwrite(fd_,data.data()+done,data.size()-done,static_cast<off_t>(offset+done));
        if(n<0 && errno==EINTR) continue;
        require(n>0,"Restore write failed"); done+=static_cast<size_t>(n);
    }
#endif
}
void Disk::flush() {
    require(writable_,"Source was opened read-only");
#ifdef _WIN32
    if(!FlushFileBuffers(handle_)) throw std::runtime_error(osError("Cannot flush restored data",device_));
#else
    require(fsync(fd_)==0,"Cannot flush restored data");
#endif
}
static void describeDevice(const std::string& path) {
    // Ошибка прав одного устройства не мешает показать остальные устройства списка.
    std::cout<<"  "<<path<<'\n';
    try {
        Disk disk(path);
        std::cout<<"    Read access: yes; size: "<<disk.size()<<" bytes; logical sector: "<<disk.sector()<<" bytes";
        if(disk.physicalSector()) std::cout<<"; physical sector: "<<disk.physicalSector()<<" bytes";
        std::cout<<"; "<<humanBytes(disk.size())<<'\n';
        try { printDeviceDetails(disk); } catch(const std::exception& e) { std::cout<<"    Device details unavailable: "<<e.what()<<'\n'; }
    } catch(const std::exception& e) { std::cout<<"    Read access: unavailable: "<<e.what()<<'\n'; }
}
void listDisks() {
    std::cout<<"Devices (read access may require administrator/root):\n";
#ifdef _WIN32
    // Перечисляем фактические имена; номера устройств не обязаны идти подряд.
    std::vector<unsigned> numbers;
    for(DWORD size=32768;size<=1024*1024;size*=2) {
        std::vector<wchar_t> names(size);
        if(QueryDosDeviceW(nullptr,names.data(),size)) {
            for(size_t pos=0;pos<names.size() && names[pos];) {
                size_t end=pos; while(end<names.size() && names[end]) ++end;
                require(end<names.size(),"Truncated device names"); std::wstring name(names.data()+pos,end-pos); pos=end+1;
                const std::wstring prefix=L"PhysicalDrive";
                if(name.size()>prefix.size() && name.compare(0,prefix.size(),prefix)==0) {
                    auto suffix=name.substr(prefix.size());
                    if(std::all_of(suffix.begin(),suffix.end(),[](wchar_t c){return c>=L'0' && c<=L'9';})) {
                        auto number=std::stoull(suffix); require(number<=UINT32_MAX,"Device number exceeds supported range"); numbers.push_back(static_cast<unsigned>(number));
                    }
                }
            }
            break;
        }
        require(GetLastError()==ERROR_INSUFFICIENT_BUFFER,"Cannot enumerate Windows disks");
        require(size<1024*1024,"Windows device list exceeds supported limit");
    }
    std::sort(numbers.begin(),numbers.end());
    for(auto number:numbers) describeDevice("\\\\.\\PhysicalDrive"+std::to_string(number));
#else
    // sysfs содержит и целые диски, и разделы. Файл partition отмечает именно раздел.
    std::error_code ec; std::filesystem::directory_iterator it("/sys/class/block",ec); require(!ec,"Cannot enumerate block devices");
    for(const auto& e:it) {
        if(std::filesystem::exists(e.path()/"partition")) continue;
        describeDevice("/dev/"+e.path().filename().string());
    }
#endif
}
