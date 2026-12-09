// Метаданные файловых систем. Все смещения ниже локальны относительно раздела
// или конкретной записи; класс Volume переводит адреса раздела в адреса диска.
#include "disk.hpp"
#include <algorithm>
#include <cstring>
#include <iostream>

namespace {
struct Ntfs {
    // sector/cluster/record — размеры в байтах; sectors — число секторов NTFS;
    // mft/mirror — номера кластеров от начала тома, не абсолютные адреса диска.
    uint64_t sector=0,cluster=0,sectors=0,mft=0,mirror=0,record=0,serial=0;
};
Ntfs ntfs(const Volume& v) {
    auto b=v.read(0,512);
    require(std::memcmp(b.data()+3,"NTFS    ",8)==0,"Selected partition is not NTFS");
    require(le(b,510,2)==0xaa55,"Invalid NTFS boot signature");
    // BPB: 11 — байт/сектор, 13 — секторов/кластер; расширенные поля:
    // 40 — число секторов, 48/56 — кластеры MFT/MFTMirr, 64 — код размера записи.
    Ntfs n; n.sector=le(b,11,2); auto spc=le(b,13,1);
    require(power2(n.sector) && n.sector>=512 && n.sector<=4096,"Invalid NTFS sector size");
    require(power2(spc) && spc<=128,"Unsupported NTFS cluster encoding");
    n.cluster=mul(n.sector,spc); n.sectors=le(b,40,8); n.mft=le(b,48,8); n.mirror=le(b,56,8); n.serial=le(b,72,8);
    require(n.sectors>0 && mul(n.sectors,n.sector)<=v.length,"NTFS volume exceeds partition");
    require(n.mft<n.sectors/spc && n.mirror<n.sectors/spc,"NTFS MFT location outside volume");
    int encoded=static_cast<int>(le(b,64,1)); if(encoded>=128) encoded-=256;
    // Знаковое поле: положительное число задаёт кластеры, отрицательное — 2^(-encoded)
    // байтов. Например, 0xF6 = -10 означает запись размером 1024 байта.
    require(encoded!=0 && encoded>=-20,"Unsupported NTFS record size");
    n.record=encoded<0 ? (uint64_t(1)<<(-encoded)) : mul(static_cast<uint64_t>(encoded),n.cluster);
    require(power2(n.record) && n.record>=512 && n.record<=1024*1024,"Invalid NTFS record size");
    return n;
}
// Update Sequence Array (USA) позволяет обнаружить неполную запись на диск:
// концы блоков содержат контрольное значение, а исходные байты хранятся в массиве USA.
Bytes fixup(Bytes r) {
    require(r.size()>=512 && std::memcmp(r.data(),"FILE",4)==0,"MFT record signature is not FILE");
    size_t usa=static_cast<size_t>(le(r,4,2)),count=static_cast<size_t>(le(r,6,2));
    // Защита MST использует шаг 512 байтов, независимо от размера сектора источника.
    require(count==r.size()/512+1 && usa>=42 && usa%2==0 && usa+count*2<=510,"Invalid MFT update sequence array");
    auto sequence=le(r,usa,2); require(sequence!=0,"Invalid MFT update sequence number");
    for(size_t i=1;i<count;++i) {
        size_t p=i*512-2;
        require(le(r,p,2)==sequence,"MFT fixup mismatch (torn or corrupt record)");
        // Только после проверки восстанавливаем оригинальные два байта блока.
        r[p]=r[usa+i*2]; r[p+1]=r[usa+i*2+1];
    }
    return r;
}
// p/size — смещение и длина атрибута внутри уже исправленной FILE-записи.
// Резидентное значение лежит в записи; нерезидентное описывает внешний поток кластеров.
struct Attr { uint32_t type; size_t p,size; bool nonresident; };
std::vector<Attr> attributes(const Bytes& r) {
    // Заголовок FILE: 20 — начало атрибутов, 24/28 — занятая/выделенная длина записи.
    size_t used=static_cast<size_t>(le(r,24,4)),allocated=static_cast<size_t>(le(r,28,4));
    require(used<=r.size() && allocated==r.size() && used>=48,"Invalid MFT record bounds");
    size_t p=static_cast<size_t>(le(r,20,2));
    size_t usaEnd=static_cast<size_t>(le(r,4,2)+le(r,6,2)*2);
    require(p>=48 && p>=usaEnd && p%8==0 && p<used,"Invalid first MFT attribute offset");
    std::vector<Attr> out;
    while(p+4<=used) {
        // 0xFFFFFFFF завершает список; остальные атрибуты имеют длину с шагом 8 байтов.
        auto type=static_cast<uint32_t>(le(r,p,4)); if(type==0xffffffffU) return out;
        require(p+16<=used,"Truncated MFT attribute");
        size_t size=static_cast<size_t>(le(r,p+4,4)); auto nr=le(r,p+8,1);
        require(nr<=1 && size>=(nr?64U:24U) && size%8==0 && size<=used-p,"Invalid MFT attribute length");
        auto nameLen=le(r,p+9,1),nameOff=le(r,p+10,2);
        require(!nameLen || (nameOff>=(nr?64U:24U) && nameOff+nameLen*2<=size),"Invalid attribute name");
        if(!nr) {
            // У резидентного атрибута +16 — длина значения, +20 — его локальное смещение.
            auto len=le(r,p+16,4),off=le(r,p+20,2);
            require(off>=24 && off<=size && len<=size-off,"Invalid resident value bounds");
        }
        out.push_back({type,p,size,nr!=0}); p+=size;
    }
    throw std::runtime_error("Missing MFT attribute end marker");
}
// VCN — кластер внутри логического потока; LCN — кластер на томе.
// Одна run-запись отображает count последовательных кластеров VCN на участок LCN.
struct Run { uint64_t vcn,count,lcn; };
std::vector<Run> runs(const Bytes& r,const Attr& a,const Ntfs& n,uint64_t expectedVcn) {
    require(a.nonresident,"MFT DATA must be nonresident");
    require(le(r,a.p+16,8)==expectedVcn,"Missing/out-of-order MFT extent");
    require(le(r,a.p+12,2)==0 && le(r,a.p+34,2)==0,"Compressed/encrypted/sparse MFT DATA unsupported");
    size_t offset=static_cast<size_t>(le(r,a.p+32,2)); require(offset>=64 && offset<a.size,"Invalid runlist offset");
    size_t p=a.p+offset,end=a.p+a.size; uint64_t vcn=expectedVcn,lcn=0;
    std::vector<Run> out; bool terminated=false;
    while(p<end) {
        unsigned header=r[p++]; if(!header) { terminated=true; break; }
        // Младшая тетрада заголовка — длина поля count, старшая — длина смещения LCN.
        // Count беззнаковый, смещение LCN знаковое и относительно ПРЕДЫДУЩЕГО run.
        unsigned lenBytes=header&15,offBytes=header>>4;
        require(lenBytes>=1 && lenBytes<=8 && offBytes>=1 && offBytes<=8 && p+lenBytes+offBytes<=end,"Invalid/sparse MFT runlist");
        uint64_t count=le(r,p,lenBytes); p+=lenBytes; uint64_t delta=le(r,p,offBytes);
        bool negative=(r[p+offBytes-1]&0x80)!=0;
        if(negative) {
            // Восстанавливаем модуль отрицательного числа в дополнительном коде,
            // не полагаясь на сдвиги знаковых типов и их возможное переполнение.
            uint64_t mask=offBytes==8?UINT64_MAX:((uint64_t(1)<<(offBytes*8))-1);
            uint64_t magnitude=((~delta)&mask)+1;
            require(magnitude<=lcn,"Negative runlist LCN"); lcn-=magnitude;
        } else lcn=add(lcn,delta);
        p+=offBytes;
        require(count>0 && lcn<n.sectors*n.sector/n.cluster && count<=n.sectors*n.sector/n.cluster-lcn,"MFT run outside NTFS volume");
        out.push_back({vcn,count,lcn}); vcn=add(vcn,count);
        require(out.size()<=65536,"Too many MFT runs");
    }
    require(terminated && !out.empty() && vcn>expectedVcn && vcn-1==le(r,a.p+24,8),"MFT runlist coverage mismatch");
    return out;
}
Bytes readStream(const Volume& v,const Ntfs& n,const std::vector<Run>& mapping,uint64_t offset,size_t count) {
    // Одна запись MFT может пересечь границу фрагмента. Читаем её частями и склеиваем
    // в порядке виртуальных адресов, даже если фрагменты на диске идут иначе.
    Bytes out; out.reserve(count);
    while(count) {
        uint64_t vcn=offset/n.cluster; const Run* found=nullptr;
        for(const auto& run:mapping) if(vcn>=run.vcn && vcn-run.vcn<run.count) { found=&run; break; }
        require(found!=nullptr,"MFT stream contains an unmapped extent");
        uint64_t inRun=offset-mul(found->vcn,n.cluster),available=mul(found->count,n.cluster)-inRun;
        size_t chunk=static_cast<size_t>(std::min<uint64_t>(count,available));
        auto bytes=v.read(add(mul(found->lcn,n.cluster),inRun),chunk);
        out.insert(out.end(),bytes.begin(),bytes.end()); count-=chunk; offset=add(offset,chunk);
    }
    return out;
}
// Один безымянный поток $DATA системного файла: резидентное значение либо runlist.
struct NtfsStream {
    Bytes resident;
    std::vector<Run> mapping;
    uint64_t size=0,initialized=0;
};
NtfsStream dataStream(const Bytes& record,const Ntfs& n) {
    auto aa=attributes(record); NtfsStream out; bool found=false; uint64_t expected=0;
    for(const auto& a:aa) require(a.type!=0x20,"System-file ATTRIBUTE_LIST extension records are not supported");
    for(const auto& a:aa) if(a.type==0x80 && le(record,a.p+9,1)==0) {
        if(!a.nonresident) {
            require(!found,"Duplicate resident DATA");
            size_t p=a.p+static_cast<size_t>(le(record,a.p+20,2)),len=static_cast<size_t>(le(record,a.p+16,4));
            out.resident=Bytes(record.begin()+static_cast<ptrdiff_t>(p),record.begin()+static_cast<ptrdiff_t>(p+len));
            out.size=len; out.initialized=len; found=true;
        } else {
            require(!found || !out.mapping.empty(),"Mixed resident/nonresident DATA");
            auto next=runs(record,a,n,expected);
            if(!found) { out.size=le(record,a.p+48,8); out.initialized=le(record,a.p+56,8); }
            expected=add(next.back().vcn,next.back().count);
            out.mapping.insert(out.mapping.end(),next.begin(),next.end()); found=true;
        }
    }
    require(found && out.initialized<=out.size,"Invalid/missing unnamed DATA");
    if(!out.mapping.empty()) require(out.size<=mul(expected,n.cluster),"DATA size exceeds runlist coverage");
    return out;
}
NtfsStream mftStream(const Volume& v,const Ntfs& n) {
    auto first=fixup(v.read(mul(n.mft,n.cluster),static_cast<size_t>(n.record)));
    require(le(first,32,8)==0 && (le(first,22,2)&1),"Invalid MFT base record");
    auto out=dataStream(first,n);
    require(!out.mapping.empty() && out.size%n.record==0,"Invalid nonresident MFT stream"); return out;
}
Bytes readData(const Volume& v,const Ntfs& n,const NtfsStream& stream,uint64_t offset,size_t count) {
    require(offset<=stream.initialized && count<=stream.initialized-offset,"Read outside initialized NTFS DATA");
    if(!stream.mapping.empty()) return readStream(v,n,stream.mapping,offset,count);
    return Bytes(stream.resident.begin()+static_cast<ptrdiff_t>(offset),stream.resident.begin()+static_cast<ptrdiff_t>(offset+count));
}
Bytes systemRecord(const Volume& v,const Ntfs& n,const NtfsStream& mft,uint64_t id) {
    auto r=fixup(readData(v,n,mft,mul(id,n.record),static_cast<size_t>(n.record)));
    require((le(r,22,2)&1) && le(r,32,8)==0,"Invalid/inactive NTFS system record"); return r;
}
void ntfsDetails(const Volume& v,const Ntfs& n) {
    uint64_t clusters=mul(n.sectors,n.sector)/n.cluster,capacity=mul(clusters,n.cluster);
    std::cout<<"  Sectors per cluster: "<<n.cluster/n.sector<<"\n  Total clusters: "<<clusters
      <<"\n  Cluster capacity: "<<capacity<<" bytes ("<<humanBytes(capacity)
      <<")\n  Partition bytes outside cluster capacity: "<<v.length-capacity<<'\n';
    auto mft=mftStream(v,n);
    std::cout<<"  MFT DATA size: "<<mft.size<<" bytes\n  MFT valid data length: "<<mft.initialized
      <<" bytes\n  MFT record capacity: "<<mft.size/n.record<<'\n';
    try {
        auto volume=systemRecord(v,n,mft,3); bool label=false,version=false;
        for(const auto& a:attributes(volume)) if(!a.nonresident) {
            size_t p=a.p+static_cast<size_t>(le(volume,a.p+20,2)),len=static_cast<size_t>(le(volume,a.p+16,4));
            if(a.type==0x60) {
                require(len%2==0,"Invalid VOLUME_NAME length");
                auto name=utf16(volume,p,len/2); std::cout<<"  NTFS label: "<<(name.empty()?"<not set>":name)<<'\n'; label=true;
            }
            if(a.type==0x70) {
                require(len>=12,"Truncated VOLUME_INFORMATION");
                std::cout<<"  NTFS version: "<<le(volume,p+8,1)<<'.'<<le(volume,p+9,1)
                  <<"\n  NTFS volume flags: 0x"<<hex(le(volume,p+10,2),4)
                  <<"\n  NTFS dirty flag: "<<((le(volume,p+10,2)&1)?"set":"clear")<<'\n'; version=true;
            }
        }
        if(!label) std::cout<<"  NTFS label: <not set>\n";
        if(!version) std::cout<<"  NTFS version: unavailable (no VOLUME_INFORMATION)\n";
    } catch(const std::exception& e) { std::cout<<"  NTFS volume metadata unavailable: "<<e.what()<<'\n'; }
    try {
        // $Bitmap (запись 6): один установленный бит означает занятый кластер.
        // Сканируем порциями, не загружая многогигабайтную карту целиком в память.
        auto bitmap=dataStream(systemRecord(v,n,mft,6),n); uint64_t bytes=add(clusters,7)/8;
        require(bitmap.initialized>=bytes,"NTFS Bitmap is shorter than cluster count");
        uint64_t used=0;
        for(uint64_t offset=0;offset<bytes;) {
            size_t count=static_cast<size_t>(std::min<uint64_t>(bytes-offset,1024*1024));
            auto part=readData(v,n,bitmap,offset,count);
            for(size_t i=0;i<part.size();++i) {
                unsigned value=part[i];
                if(offset+i==bytes-1 && clusters%8) value&=(1U<<static_cast<unsigned>(clusters%8))-1;
                while(value) { used+=value&1U; value>>=1; }
            }
            offset+=count;
        }
        require(used<=clusters,"Invalid NTFS Bitmap usage");
        std::cout<<"  Used clusters (Bitmap): "<<used<<"\n  Free clusters (Bitmap): "<<clusters-used
          <<"\n  Used space (Bitmap): "<<mul(used,n.cluster)<<" bytes ("<<humanBytes(mul(used,n.cluster))
          <<")\n  Free space (Bitmap): "<<mul(clusters-used,n.cluster)<<" bytes ("<<humanBytes(mul(clusters-used,n.cluster))<<")\n";
    } catch(const std::exception& e) { std::cout<<"  NTFS Bitmap statistics unavailable: "<<e.what()<<'\n'; }
    std::cout<<"  NTFS format name component limit: 255 UTF-16 code units\n"
      <<"  NTFS format mechanisms: Unicode names, ACL, compression, EFS, sparse files, hard links, reparse points, named streams, quotas\n"
      <<"  Runtime support and user quotas depend on the mounted driver; see OS volume details\n"
      <<"  MFT reservation zone / reserved clusters: runtime OS data, not inferred from Bitmap\n";
}
uint32_t crc32c(const Bytes& b,size_t length) {
    // CRC32C/Castagnoli отличается от CRC32 GPT полиномом. Для суперблока ext4
    // начальное значение ~0, финального инвертирования результата здесь нет.
    uint32_t crc=0xffffffffU;
    for(size_t i=0;i<length;++i) { crc^=b[i]; for(int bit=0;bit<8;++bit) crc=(crc>>1)^((crc&1)?0x82f63b78U:0U); }
    return crc;
}
void ext(const Volume& v,const Bytes& s) {
    // Основной суперблок ext расположен на 1024-м байте раздела и имеет длину 1024.
    // Счётчики: 0 — inode, 4/8/12 — всего/резерв/свободно блоков, 16 — свободно inode.
    auto compat=le(s,92,4),incompat=le(s,96,4),ro=le(s,100,4);
    auto rev=le(s,76,4); require(rev<=1,"Unsupported ext revision");
    auto logBlock=le(s,24,4); require(logBlock<=6,"Invalid ext block size");
    uint64_t block=uint64_t(1024)<<logBlock;
    uint64_t blocks=le(s,4,4),freeBlocks=le(s,12,4),reserved=le(s,8,4);
    if(incompat&0x80) {
        // При INCOMPAT_64BIT старшие половины счётчиков находятся по смещениям
        // 336, 340 и 344. Без этого признака используются только младшие 32 бита.
        blocks|=le(s,336,4)<<32; reserved|=le(s,340,4)<<32; freeBlocks|=le(s,344,4)<<32;
        auto desc=le(s,254,2); require(desc>=64 && desc<=block && desc%8==0,"Invalid ext4 descriptor size");
    }
    auto inodes=le(s,0,4),freeInodes=le(s,16,4),bpg=le(s,32,4),ipg=le(s,40,4),first=le(s,20,4);
    uint64_t inodeSize=rev?le(s,88,2):128;
    require(blocks>first && mul(blocks,block)<=v.length,"ext filesystem exceeds partition");
    require(first==(block==1024?1U:0U),"Invalid ext first data block");
    require(freeBlocks<=blocks && reserved<=blocks && freeInodes<=inodes,"Invalid ext free/reserved counters");
    require(inodes>0 && bpg>0 && ipg>0 && power2(inodeSize) && inodeSize>=128 && inodeSize<=block,"Invalid ext geometry");
    uint64_t groups=add(blocks-first,bpg-1)/bpg;
    require(inodes<=mul(groups,ipg),"Invalid ext inode/group count");
    bool modern=(incompat&(0x40|0x80|0x200|0x2000|0x8000|0x10000)) || (ro&(0x8|0x10|0x20|0x40|0x100|0x200|0x400));
    // Сигнатура 0xEF53 общая для ext2/ext3/ext4. Уточняем поколение по возможностям;
    // при отсутствии характерных признаков честно выводим только семейство.
    std::cout<<"  Filesystem: "<<(modern?"ext4":((compat&4)?"ext3/ext4 family":"ext2/ext4 family"))<<'\n';
    if(ro&0x400) {
        // RO_COMPAT_METADATA_CSUM: CRC32C охватывает первые 1020 байтов, включая UUID.
        // Последние четыре байта содержат саму контрольную сумму и в расчёт не входят.
        require(le(s,373,1)==1,"Unsupported ext4 checksum type");
        require(crc32c(s,1020)==le(s,1020,4),"ext4 superblock CRC32C mismatch");
        std::cout<<"  Superblock CRC32C: valid\n";
    }
    std::string uuid;
    // UUID ext выводится в порядке байтов; смешанный порядок полей GUID здесь не нужен.
    for(size_t i=0;i<16;++i) { if(i==4 || i==6 || i==8 || i==10) uuid+='-'; uuid+=hex(le(s,104+i,1),2); }
    std::cout<<"  Label: "<<cleanText(s,120,16)<<"\n  UUID: "<<uuid
      <<"\n  Block size: "<<block<<" bytes\n  Blocks: "<<blocks<<"\n  Free blocks: "<<freeBlocks
      <<"\n  Reserved blocks: "<<reserved<<"\n  Filesystem size: "<<mul(blocks,block)<<" bytes"
      <<"\n  Free space (superblock counter): "<<mul(freeBlocks,block)<<" bytes"
      <<"\n  Inodes: "<<inodes<<"\n  Free inodes: "<<freeInodes<<"\n  Inode size: "<<inodeSize
      <<" bytes\n  Block groups: "<<groups<<"\n  Blocks per group: "<<bpg<<"\n  Inodes per group: "<<ipg
      <<"\n  State: 0x"<<hex(le(s,58,2))<<"\n  Feature compat: 0x"<<hex(compat)
      <<"\n  Feature incompat: 0x"<<hex(incompat)<<"\n  Feature ro_compat: 0x"<<hex(ro)<<'\n';
    std::cout<<"  Features:";
    if(compat&4) std::cout<<" journal";
    if(incompat&0x40) std::cout<<" extents";
    if(incompat&0x80) std::cout<<" 64bit";
    if(incompat&0x200) std::cout<<" flex_bg";
    if(incompat&0x10000) std::cout<<" encryption";
    if(ro&0x200) std::cout<<" bigalloc";
    if(ro&0x400) std::cout<<" metadata_csum";
    std::cout<<"\n  Scope: superblock only; feature-dependent file data is not interpreted\n";
}
}
void inspectFs(const Disk& d,const Partition& p) {
    // Выбор анализатора по данным тома: тип раздела MBR/GPT может быть неточным.
    Volume v(d,p); require(v.length>=512,"Partition too small"); auto boot=v.read(0,512);
    if(std::memcmp(boot.data()+3,"NTFS    ",8)==0) {
        auto n=ntfs(v);
        std::cout<<"  Filesystem: NTFS\n  Bytes per sector: "<<n.sector<<"\n  Cluster size: "<<n.cluster
          <<" bytes\n  Total sectors: "<<n.sectors<<"\n  Filesystem size: "<<mul(n.sectors,n.sector)
          <<" bytes\n  Serial number: "<<hex(n.serial,16)<<"\n  MFT cluster: "<<n.mft
          <<"\n  MFT mirror cluster: "<<n.mirror<<"\n  MFT partition offset: "<<mul(n.mft,n.cluster)
          <<" bytes\n  MFT disk offset: "<<add(v.base,mul(n.mft,n.cluster))<<" bytes"
          <<"\n  MFT record size: "<<n.record<<" bytes\n";
        try { ntfsDetails(v,n); }
        catch(const std::exception& e) { std::cout<<"  NTFS extended metadata unavailable: "<<e.what()<<'\n'; }
        return;
    }
    if(v.length>=2048) { auto s=v.read(1024,1024); if(le(s,56,2)==0xef53) { ext(v,s); return; } }
    if(p.type.find("MSR")!=std::string::npos) std::cout<<"  Filesystem: none expected (Microsoft Reserved partition)\n";
    else std::cout<<"  Filesystem: unknown or unsupported\n";
}
void showMft(const Disk& d,const Partition& p,uint64_t start,uint64_t limit) {
    Volume v(d,p); auto n=ntfs(v);
    // Запись №0 описывает сам файл $MFT. Её начало известно из BPB; следующие записи
    // уже нельзя искать простым прибавлением адреса, поскольку MFT бывает фрагментирована.
    // 0x80 — $DATA; нулевая длина имени выбирает основной, безымянный поток MFT.
    // $ATTRIBUTE_LIST (0x20) самой MFT потребовал бы дополнительного обхода записей.
    auto stream=mftStream(v,n); const auto& mapping=stream.mapping;
    uint64_t dataSize=stream.size,initialized=stream.initialized;
    uint64_t records=dataSize/n.record;
    require(start<records,"Start record outside MFT");
    uint64_t end=std::min(records,add(start,limit));
    std::cout<<"MFT DATA size: "<<dataSize<<" bytes\nMFT records: "<<records<<"\nMFT runs: "<<mapping.size()<<'\n';
    uint64_t errors=0;
    for(uint64_t i=start;i<end;++i) {
        std::cout<<"Record "<<i<<": ";
        // Выделенные, но ещё не инициализированные байты не трактуем как FILE-записи.
        if(add(mul(i,n.record),n.record)>initialized) { std::cout<<"uninitialized\n"; continue; }
        try {
            auto r=readStream(v,n,mapping,mul(i,n.record),static_cast<size_t>(n.record));
            if(std::all_of(r.begin(),r.end(),[](uint8_t c){return c==0;})) { std::cout<<"empty\n"; continue; }
            r=fixup(std::move(r)); auto aa=attributes(r);
            auto flags=le(r,22,2); std::string name; int rank=-1; uint64_t size=0; bool hasSize=false,list=false;
            std::string types;
            for(const auto& a:aa) {
                if(!types.empty()) types+=','; types+="0x"+hex(a.type);
                if(a.type==0x20) list=true;
                if(a.type==0x30 && !a.nonresident) {
                    // $FILE_NAME: 64 — длина имени, 65 — namespace, 66 — UTF-16LE.
                    size_t value=a.p+static_cast<size_t>(le(r,a.p+20,2)); auto len=le(r,a.p+16,4);
                    require(len>=66,"Short FILE_NAME attribute"); size_t chars=static_cast<size_t>(le(r,value+64,1));
                    require(66+chars*2<=len,"Truncated FILE_NAME");
                    int ns=static_cast<int>(le(r,value+65,1)); require(ns<=3,"Invalid FILE_NAME namespace");
                    int score=ns==2?0:(ns==0?1:2);
                    // Namespace 2 — короткое DOS-имя; предпочитаем длинное Win32-имя.
                    if(score>rank) { name=utf16(r,value+66,chars); rank=score; }
                }
                if(a.type==0x80 && le(r,a.p+9,1)==0) {
                    // Для внешнего $DATA общий логический размер берём из extent с VCN 0.
                    if(!a.nonresident) { size=le(r,a.p+16,4); hasSize=true; }
                    else if(le(r,a.p+16,8)==0) { size=le(r,a.p+48,8); hasSize=true; }
                }
            }
            std::cout<<((flags&1)?"in-use":"unused/deleted")<<", "<<((flags&2)?"directory":"file")
              <<", sequence="<<le(r,16,2)<<", name="<<(name.empty()?"<no FILE_NAME>":name);
            if(hasSize) std::cout<<", size="<<size;
            if(le(r,32,8)) std::cout<<", extension of record "<<(le(r,32,8)&0x0000ffffffffffffULL);
            // В ссылке на базовую запись младшие 48 бит — её номер, старшие — sequence.
            std::cout<<", attributes=["<<types<<']';
            if(list) std::cout<<", ATTRIBUTE_LIST: extension attributes not followed";
            std::cout<<'\n';
        // Сбой одной FILE-записи не скрывает остальные, но итоговый код будет ненулевым.
        } catch(const std::exception& e) { ++errors; std::cout<<"ERROR: "<<e.what()<<'\n'; }
    }
    require(!errors,std::to_string(errors)+" MFT record(s) failed validation");
}
