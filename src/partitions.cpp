// Разметка диска. LBA (Logical Block Address) — номер логического сектора диска.
// Файловые системы здесь не разбираются: результатом служат границы разделов.
#include "disk.hpp"
#include <algorithm>
#include <iostream>
#include <set>
#include <cstring>

namespace {
bool extended(uint64_t t) { return t==0x05 || t==0x0f || t==0x85; }
std::string mbrType(uint64_t t) {
    // Код 0x07 допускает несколько ФС; окончательное распознавание идёт по их метаданным.
    std::string s="0x"+hex(t,2);
    if(t==7) s+=" (NTFS/exFAT/HPFS candidate)";
    if(t==0x83) s+=" (Linux filesystem candidate)";
    if(t==0xb || t==0xc) s+=" (FAT32 candidate)";
    if(extended(t)) s+=" (extended container)";
    return s;
}
void bounds(const Disk& d,uint64_t first,uint64_t count) {
    // Проверяем через вычитание, чтобы first + count не переполнило 64-битное число.
    uint64_t total=d.size()/d.sector();
    require(first>0 && count>0 && first<total && count<=total-first,"Invalid partition bounds");
}
void noOverlap(const std::vector<Partition>& v) {
    // После сортировки достаточно сравнить конец каждого раздела с началом следующего.
    auto sorted=v;
    std::sort(sorted.begin(),sorted.end(),[](const auto& a,const auto& b){return a.first<b.first;});
    for(size_t i=1;i<sorted.size();++i)
        require(add(sorted[i-1].first,sorted[i-1].sectors)<=sorted[i].first,"Overlapping partitions");
}
// Одна копия GPT: заголовок и байты таблицы. first/last — допустимый диапазон данных,
// entryLba — адрес таблицы, backup — адрес второго заголовка (всё в секторах диска).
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
    // Основные поля заголовка: 12 — размер, 16 — CRC32, 24/32 — свой/резервный LBA,
    // 40/48 — первый/последний usable LBA, 72/80/84 — адрес, число и размер записей.
    uint64_t hs=le(g.h,12,4);
    require(hs>=92 && hs<=d.sector() && le(g.h,20,4)==0,"Invalid GPT header size/reserved field");
    Bytes check(g.h.begin(),g.h.begin()+static_cast<ptrdiff_t>(hs));
    // При расчёте CRC32 поле самой контрольной суммы должно быть обнулено.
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
    // CRC охватывает точные байты записей; для проверки расположения таблицы её размер
    // дополнительно округляется до полных секторов. Лимит защищает от огромных аллокаций.
    require(bytes<=16*1024*1024,"GPT table exceeds supported 16 MiB limit");
    require(g.entryLba>1 && g.entryLba<total && sectors<=total-g.entryLba,"GPT table outside disk");
    uint64_t end=add(g.entryLba,sectors);
    require(lba==1 ? end<=g.first : (g.entryLba>g.last && end<=lba),"GPT metadata overlaps usable space/header");
    g.entries=d.read(mul(g.entryLba,d.sector()),static_cast<size_t>(bytes));
    require(crc32(g.entries)==le(g.h,88,4),"GPT entries CRC32 mismatch");
    return g;
}
std::vector<Partition> parseGpt(const Disk& d,LayoutInfo& layout) {
    require(d.size()%d.sector()==0,"GPT disk length is not sector-aligned");
    Gpt primary,backup; std::string pe,be;
    // Копии проверяются независимо: повреждение основной допускает чтение резервной.
    // В этой реализации заголовки ожидаются на LBA 1 и последнем секторе источника.
    try { primary=readGpt(d,1); } catch(const std::exception& e) { pe=e.what(); }
    try { backup=readGpt(d,d.size()/d.sector()-1); } catch(const std::exception& e) { be=e.what(); }
    require(pe.empty() || be.empty(),"Both GPT copies invalid: primary: "+pe+"; backup: "+be);
    if(pe.empty() && be.empty()) {
        // Корректные CRC ещё не гарантируют согласованность двух копий таблицы.
        require(guid(primary.h,56)==guid(backup.h,56) && primary.first==backup.first && primary.last==backup.last &&
                primary.count==backup.count && primary.entrySize==backup.entrySize && primary.entries==backup.entries,
                "Primary and backup GPT disagree");
    }
    std::cout<<"Partition scheme: GPT\n";
    if(!pe.empty()) std::cout<<"Warning: primary GPT invalid ("<<pe<<"); using backup\n";
    if(!be.empty()) std::cout<<"Warning: backup GPT invalid ("<<be<<")\n";
    const Gpt& g=pe.empty()?primary:backup;
    layout.scheme="GPT"; layout.complete=pe.empty() && be.empty();
    layout.metadata.push_back({0,d.sector()});
    if(pe.empty()) {
        layout.metadata.push_back({d.sector(),d.sector()});
        layout.metadata.push_back({mul(primary.entryLba,d.sector()),mul(add(mul(primary.count,primary.entrySize),d.sector()-1)/d.sector(),d.sector())});
    }
    if(be.empty()) {
        layout.metadata.push_back({d.size()-d.sector(),d.sector()});
        layout.metadata.push_back({mul(backup.entryLba,d.sector()),mul(add(mul(backup.count,backup.entrySize),d.sector()-1)/d.sector(),d.sector())});
    }
    std::cout<<"Disk GUID: "<<guid(g.h,56)<<"\nGPT CRC32: valid (selected copy)\n";
    std::cout<<"GPT first usable LBA: "<<g.first<<"\nGPT last usable LBA: "<<g.last
      <<"\nGPT usable size: "<<mul(g.last-g.first+1,d.sector())<<" bytes ("<<humanBytes(mul(g.last-g.first+1,d.sector()))
      <<")\nGPT entry capacity: "<<g.count<<"\nGPT entry size: "<<g.entrySize<<" bytes"
      <<"\nGPT selected table LBA: "<<g.entryLba<<"\nGPT alternate header LBA: "<<g.backup<<'\n';
    std::vector<Partition> out; std::set<std::string> ids;
    for(uint32_t i=0;i<g.count;++i) {
        size_t p=static_cast<size_t>(i)*g.entrySize;
        bool empty=true; for(size_t j=0;j<16;++j) if(g.entries[p+j]) empty=false;
        // Нулевой GUID типа означает неиспользуемую запись; её номер не переиспользуем.
        if(empty) continue;
        uint64_t first=le(g.entries,p+32,8),last=le(g.entries,p+40,8);
        // Обе границы GPT включительные, поэтому число секторов равно last - first + 1.
        require(first>=g.first && last<=g.last && first<=last,"GPT partition outside usable range");
        auto id=guid(g.entries,p+16);
        require(id!="00000000-0000-0000-0000-000000000000" && ids.insert(id).second,"Invalid/duplicate partition GUID");
        auto type=guid(g.entries,p);
        if(type=="EBD0A0A2-B9E5-4433-87C0-68B6B72699C7") type+=" (Microsoft basic data)";
        if(type=="0FC63DAF-8483-4772-8E79-3D69D8477DE4") type+=" (Linux filesystem)";
        if(type=="C12A7328-F81F-11D2-BA4B-00A0C93EC93B") type+=" (EFI System Partition)";
        if(type=="E3C9E316-0B5C-4DB8-817D-F92DF00215AE") type+=" (Microsoft Reserved - MSR; no filesystem expected)";
        if(type=="DE94BBA4-06D1-4D40-A16A-BFD50179D6AC") type+=" (Windows Recovery)";
        if(type=="0657FD6D-A4AB-43C4-84E5-0933C84B4F4F") type+=" (Linux swap)";
        Partition part{i+1,first,last-first+1,type,utf16(g.entries,p+56,36),false};
        std::cout<<"GPT entry "<<i+1<<": unique GUID="<<id<<", attributes=0x"<<hex(le(g.entries,p+48,8),16)<<'\n';
        out.push_back(part);
    }
    noOverlap(out); return out;
}
}
std::vector<Partition> partitions(const Disk& d,LayoutInfo* result) {
    LayoutInfo temporary; LayoutInfo& layout=result?*result:temporary; layout=LayoutInfo{};
    require(d.size()>=mul(2,d.sector()),"Source too small for a partitioned disk");
    auto m=d.read(0,512); require(le(m,510,2)==0xaa55,"Missing MBR signature (expected whole disk, not a partition)");
    bool protective=false; unsigned used=0;
    // GPT тоже содержит MBR в секторе 0. Раздел 0xEE защищает её от старых MBR-утилит.
    for(size_t i=0;i<4;++i) { auto t=le(m,446+16*i+4,1); if(t) ++used; if(t==0xee) protective=true; }
    Bytes next;
    // MBR-копия хранит только служебные секторы, а LBA 1 может быть данными.
    // Для полного диска ошибка чтения всегда существенна; для снимка допустим пробел.
    try { next=d.read(d.sector(),8); } catch(const std::exception&) { if(!d.isSnapshot() || protective) throw; }
    if(protective || (next.size()==8 && std::memcmp(next.data(),"EFI PART",8)==0)) {
        // Гибридную таблицу не объединяем: MBR и GPT могут описывать одни области дважды.
        require(!protective || used==1,"Hybrid MBR/GPT is not supported"); return parseGpt(d,layout);
    }
    layout.scheme="MBR"; layout.metadata.push_back({0,d.sector()});
    std::cout<<"Partition scheme: MBR\nDisk signature: 0x"<<hex(le(m,440,4),8)<<'\n';
    std::vector<Partition> out,primary; uint64_t extBase=0,extSize=0;
    // Таблица MBR: четыре записи по 16 байтов со смещения 446.
    // В записи: +0 — флаг загрузки, +4 — тип, +8 — первый LBA, +12 — число секторов.
    for(unsigned i=0;i<4;++i) {
        size_t p=446+16*i; uint64_t t=le(m,p+4,1),first=le(m,p+8,4),n=le(m,p+12,4),boot=le(m,p,1);
        if(!t) { require(!first && !n,"Nonempty unused MBR entry"); continue; }
        require(boot==0 || boot==0x80,"Invalid MBR boot flag"); bounds(d,first,n);
        Partition part{i+1,first,n,mbrType(t),"",boot==0x80}; primary.push_back(part);
        if(extended(t)) {
            // Расширенный раздел — контейнер для EBR, а не отдельная файловая система.
            // Проверяем его пересечения вместе с основными разделами, но не добавляем в out.
            require(!extBase,"Multiple extended containers unsupported"); extBase=first; extSize=n;
            layout.containers.push_back(part);
            std::cout<<"Extended container: slot "<<i+1<<", LBA="<<first<<", sectors="<<n<<'\n';
        } else out.push_back(part);
    }
    noOverlap(primary);
    std::set<uint64_t> seen; uint64_t current=extBase; unsigned number=5;
    // Каждый EBR описывает логический раздел и ссылку на следующий EBR.
    // Посещённые LBA и лимит длины предотвращают зацикливание на повреждённом диске.
    while(current) {
        require(seen.size()<4096 && seen.insert(current).second,"EBR loop or chain limit exceeded");
        require(current>=extBase && current<add(extBase,extSize),"EBR outside extended container");
        auto e=d.read(mul(current,d.sector()),512); require(le(e,510,2)==0xaa55,"Invalid EBR signature");
        layout.metadata.push_back({mul(current,d.sector()),d.sector()});
        require(le(e,478+4,1)==0 && le(e,494+4,1)==0,"Unexpected third/fourth EBR entry");
        uint64_t t=le(e,450,1),relative=le(e,454,4),n=le(e,458,4);
        require(t && !extended(t) && relative>0,"Invalid logical partition entry");
        // ВАЖНО: начало данных первой записи отсчитывается от ТЕКУЩЕГО EBR.
        uint64_t first=add(current,relative); bounds(d,first,n);
        require(first>=extBase && add(first,n)<=add(extBase,extSize),"Logical partition outside extended container");
        auto boot=le(e,446,1); require(boot==0 || boot==0x80,"Invalid EBR boot flag");
        out.push_back({number++,first,n,mbrType(t),"",boot==0x80});
        auto linkType=le(e,466,1),link=le(e,470,4),linkSize=le(e,474,4);
        if(!linkType) { require(!link && !linkSize,"Invalid empty EBR link"); break; }
        require(extended(linkType) && link && linkSize,"Invalid EBR link");
        // А ссылка второй записи отсчитывается от НАЧАЛА расширенного контейнера.
        current=add(extBase,link);
        require(current<add(extBase,extSize) && linkSize<=add(extBase,extSize)-current,"EBR link outside container");
    }
    noOverlap(out);
    // Даже корректные границы разделов не должны включать служебный сектор EBR.
    for(auto ebr:seen) for(const auto& p:out)
        require(ebr<p.first || ebr>=add(p.first,p.sectors),"EBR overlaps partition data");
    return out;
}
