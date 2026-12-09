#pragma once
// Общие типы и интерфейс чтения. Анализаторы работают с байтами и не зависят от ОС.
#include <cstdint>
#include <cstddef>
#include <string>
#include <vector>
#include <stdexcept>
#include <limits>
using Bytes = std::vector<uint8_t>;
// Все ошибки разбора передаются исключениями; CLI перехватывает их и выводит сообщение.
inline void require(bool ok, const std::string& s) { if(!ok) throw std::runtime_error(s); }
// Адреса и размеры берутся с диска: проверяем переполнение до вычисления смещения.
inline uint64_t add(uint64_t a,uint64_t b) { require(b<=UINT64_MAX-a,"Integer overflow"); return a+b; }
inline uint64_t mul(uint64_t a,uint64_t b) { require(!a || b<=UINT64_MAX/a,"Integer overflow"); return a*b; }
// Чтение n байтов little-endian по смещению p без приведения указателей к структурам.
// Так результат не зависит от выравнивания памяти и упаковки структур компилятора.
inline uint64_t le(const Bytes& b,size_t p,size_t n) {
    require(n<=8 && p<=b.size() && n<=b.size()-p,"Truncated structure");
    uint64_t v=0; for(size_t i=0;i<n;++i) v|=uint64_t(b[p+i])<<(8*i); return v;
}
inline bool power2(uint64_t v) { return v && !(v&(v-1)); }
// CRC32 применяется к GPT; CRC32C суперблока ext4 реализована отдельно.
uint32_t crc32(const Bytes& b);
std::string hex(uint64_t v,int width=0);
std::string utf16(const Bytes& b,size_t p,size_t units);
std::string cleanText(const Bytes& b,size_t p,size_t n);
std::string guid(const Bytes& b,size_t p);
std::string humanBytes(uint64_t bytes);
// Диапазон сырых служебных байтов; используется также при проверке копии без диска.
struct DiskRange { uint64_t offset=0; Bytes data; };
// Владеет файловым дескриптором/Windows HANDLE и закрывает его при уничтожении (RAII).
// offset и count всегда в байтах от начала источника; read возвращает ровно count байтов.
class Disk {
public:
    explicit Disk(const std::string& path,uint32_t sectorOverride=0,bool writable=false);
    Disk(uint64_t bytes,uint32_t sector,std::vector<DiskRange> ranges);
    ~Disk();
    // Копирование запрещено: два объекта не должны закрывать один и тот же дескриптор.
    Disk(const Disk&)=delete;
    Disk& operator=(const Disk&)=delete;
    Bytes read(uint64_t offset,size_t count) const;
    uint64_t size() const { return size_; }
    uint32_t sector() const { return sector_; }
    uint32_t physicalSector() const { return physicalSector_; }
    bool isDevice() const { return device_; }
    bool isSnapshot() const { return memory_; }
    const std::string& path() const { return path_; }
    std::string identity() const;
    intptr_t nativeHandle() const;
    void guardRestore() const;
    void write(uint64_t offset,const Bytes& data);
    void flush();
private:
#ifdef _WIN32
    void* handle_=nullptr;
#else
    int fd_=-1;
#endif
    uint64_t size_=0; // Полный размер источника в байтах.
    uint32_t sector_=512;
    uint32_t physicalSector_=0; // 0 означает, что физический размер не запрошен/неизвестен.
    bool device_=false;
    bool writable_=false,memory_=false;
    std::string path_;
    std::vector<DiskRange> ranges_;
    // Низкоуровневое чтение; для устройства вызывается уже с выровненным запросом.
    void rawRead(uint64_t offset,uint8_t* buffer,size_t count) const;
};
// first и sectors заданы в логических секторах ДИСКА, а не файловой системы.
// number сохраняет номер записи таблицы; логические MBR-разделы нумеруются с 5.
struct Partition {
    unsigned number=0;
    uint64_t first=0,sectors=0;
    std::string type,name;
    bool bootable=false;
};
struct MetadataRange { uint64_t offset=0,length=0; };
struct LayoutInfo {
    std::string scheme;
    bool complete=true;
    std::vector<MetadataRange> metadata;
    std::vector<Partition> containers;
};
std::vector<Partition> partitions(const Disk& disk,LayoutInfo* layout=nullptr);
void inspectFs(const Disk& disk,const Partition& p);
void showMft(const Disk& disk,const Partition& p,uint64_t start,uint64_t limit);
void listDisks();
// Представление одного раздела: переводит локальное смещение в адрес на всём диске.
// Проверка границ не позволяет повреждённой ФС читать данные соседнего раздела.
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
