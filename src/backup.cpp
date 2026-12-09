// Резервируется только разметка: MBR/EBR или обе копии GPT. Данные разделов сюда
// не входят. Запись разрешена отдельной командой после проверки плана и сохранения отката.
#include "backup.hpp"
#include "disk.hpp"
#include "hash.hpp"
#include "platform.hpp"
#include "../third_party/nlohmann/json.hpp"
#include <algorithm>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#include <cerrno>
#endif

namespace {
using Json=nlohmann::json;
namespace fs=std::filesystem;
constexpr uint64_t MaxMetadata=64*1024*1024,MaxJson=256*1024*1024;
uint64_t decimal(const Json& value) {
    require(value.is_string(),"64-bit backup numbers must be decimal strings"); auto text=value.get<std::string>();
    require(!text.empty() && text.size()<=20 && std::all_of(text.begin(),text.end(),[](char c){return c>='0' && c<='9';}),"Invalid backup number");
    return std::stoull(text);
}
uint32_t sectorSize(const Json& p) {
    require(p.at("sector_size").is_number_unsigned(),"Invalid backup sector size");
    auto n=p.at("sector_size").get<uint64_t>();
    require(power2(n) && n>=512 && n<=65536,"Invalid backup sector size"); return static_cast<uint32_t>(n);
}
Bytes fileBytes(const fs::path& path,uint64_t limit) {
    require(fs::is_regular_file(fs::symlink_status(path)),"Backup component must be a regular file, not a symlink");
    auto size=fs::file_size(path); require(size<=limit,"Backup file exceeds size limit");
    std::ifstream file(path,std::ios::binary); require(file.good(),"Cannot open backup component");
    Bytes out(static_cast<size_t>(size)); file.read(reinterpret_cast<char*>(out.data()),static_cast<std::streamsize>(size));
    require(static_cast<uint64_t>(file.gcount())==size,"Incomplete backup component read");
    require(file.peek()==std::char_traits<char>::eof(),"Backup component changed while reading"); return out;
}
// Создаём новый файл атомарно. Существующий источник, копию или файл отката не затираем.
void saveNew(const fs::path& path,const Bytes& bytes) {
#ifdef _WIN32
    HANDLE file=CreateFileW(path.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
    require(file!=INVALID_HANDLE_VALUE,"Cannot create new backup file (already exists or access denied)");
    try {
        size_t done=0;
        while(done<bytes.size()) {
            DWORD size=static_cast<DWORD>(std::min<size_t>(bytes.size()-done,1024*1024)),written=0;
            require(WriteFile(file,bytes.data()+done,size,&written,nullptr)!=0 && written==size,"Incomplete backup write"); done+=written;
        }
        require(FlushFileBuffers(file)!=0,"Cannot flush backup file; restore was not started");
    } catch(...) { CloseHandle(file); throw; }
    CloseHandle(file);
#else
    int file=open(path.c_str(),O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
    require(file>=0,"Cannot create new backup file (already exists or access denied)");
    try {
        size_t done=0;
        while(done<bytes.size()) {
            auto n=write(file,bytes.data()+done,bytes.size()-done);
            if(n<0 && errno==EINTR) continue;
            require(n>0,"Incomplete backup write"); done+=static_cast<size_t>(n);
        }
        require(fsync(file)==0,"Cannot flush backup file; restore was not started");
    } catch(...) { close(file); throw; }
    require(close(file)==0,"Cannot close backup file");
    // Подтверждаем также создание имени файла в каталоге перед возможной записью диска.
    auto parent=path.parent_path(); if(parent.empty()) parent=".";
    int directory=open(parent.c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC);
    require(directory>=0,"Cannot open backup directory for sync"); int result=fsync(directory); close(directory);
    require(result==0,"Cannot sync backup directory");
#endif
}
void saveText(const fs::path& path,const std::string& text) { saveNew(path,Bytes(text.begin(),text.end())); }
std::vector<Partition> quietPartitions(const Disk& d,LayoutInfo& layout) {
    struct Quiet {
        std::ostringstream sink; std::streambuf* previous;
        Quiet():previous(std::cout.rdbuf(sink.rdbuf())) {} ~Quiet(){std::cout.rdbuf(previous);}
    } quiet;
    return partitions(d,&layout);
}
std::vector<MetadataRange> normalized(std::vector<MetadataRange> ranges) {
    std::sort(ranges.begin(),ranges.end(),[](const auto& a,const auto& b){return a.offset<b.offset;});
    std::vector<MetadataRange> out;
    for(auto r:ranges) {
        require(r.length>0,"Empty metadata range");
        if(!out.empty() && r.offset<=add(out.back().offset,out.back().length)) {
            uint64_t end=std::max(add(r.offset,r.length),add(out.back().offset,out.back().length)); out.back().length=end-out.back().offset;
        } else out.push_back(r);
    }
    return out;
}
std::string rawDigest(const std::vector<DiskRange>& ranges) {
    Json manifest=Json::array();
    for(const auto& r:ranges) manifest.push_back({{"offset",std::to_string(r.offset)},{"length",std::to_string(r.data.size())},{"sha256",sha256(r.data)}});
    return sha256(manifest.dump());
}
std::string now() {
    auto value=std::time(nullptr); std::tm t{};
#ifdef _WIN32
    require(gmtime_s(&t,&value)==0,"Cannot get backup time");
#else
    require(gmtime_r(&value,&t)!=nullptr,"Cannot get backup time");
#endif
    std::ostringstream out; out<<std::put_time(&t,"%Y-%m-%dT%H:%M:%SZ"); return out.str();
}
Json segmentsJson(const std::vector<DiskRange>& ranges,uint32_t sector) {
    Json out=Json::array();
    for(const auto& r:ranges) out.push_back({{"offset",std::to_string(r.offset)},{"length",std::to_string(r.data.size())},
        {"first_lba",std::to_string(r.offset/sector)},{"sectors",std::to_string(r.data.size()/sector)},
        {"sha256",sha256(r.data)},{"data",base64(r.data)}});
    return out;
}
Json sourceInfo(const Disk& d) {
    auto info=deviceDetails(d);
    return {{"path",d.path()},{"device",d.isDevice()},{"identity",d.identity()},{"model",info.model},{"serial",info.serial}};
}
Json envelope(const Json& payload) {
    return {{"format","diskinfo.layout"},{"version",1},{"payload",payload},{"sha256",sha256(payload.dump())}};
}
std::string binName(size_t i,uint64_t lba) {
    std::ostringstream out; out<<"sector-"<<std::setfill('0')<<std::setw(4)<<i<<"-lba-"<<lba<<".bin"; return out.str();
}
Json readEnvelope(const fs::path& path) {
    auto bytes=fileBytes(path,MaxJson); std::vector<std::set<std::string>> keys;
    auto callback=[&](int depth,Json::parse_event_t event,Json& value) {
        require(depth<32,"Backup JSON nesting exceeds limit");
        if(event==Json::parse_event_t::object_start) keys.emplace_back();
        else if(event==Json::parse_event_t::key) require(!keys.empty() && keys.back().insert(value.get<std::string>()).second,"Duplicate backup JSON key");
        else if(event==Json::parse_event_t::object_end) { require(!keys.empty(),"Invalid backup object"); keys.pop_back(); }
        return true;
    };
    auto root=Json::parse(bytes.begin(),bytes.end(),callback);
    require(root.is_object() && root.at("format")=="diskinfo.layout" && root.at("version")==1,"Unknown backup format/version");
    require(root.at("sha256").is_string() && root.at("sha256")==sha256(root.at("payload").dump()),"Backup envelope SHA-256 mismatch");
    return root.at("payload");
}
struct Backup {
    Json payload;
    uint64_t size=0;
    uint32_t sector=0;
    std::vector<DiskRange> ranges;
    std::vector<Partition> parts;
};
Backup validatePayload(Json p,const fs::path& directory,unsigned depth=0) {
    require(depth<=1 && p.is_object(),"Invalid nested backup payload");
    Backup b; b.size=decimal(p.at("disk_size")); b.sector=sectorSize(p);
    require(b.size>=mul(2,b.sector) && b.size%b.sector==0,"Invalid backup disk geometry");
    auto scheme=p.at("scheme").get<std::string>(),kind=p.at("kind").get<std::string>(),encoding=p.at("encoding").get<std::string>();
    require(scheme=="GPT" || scheme=="MBR","Unknown backup partition scheme");
    require(kind=="layout" || kind=="rollback","Unknown backup kind");
    require(encoding=="base64" || encoding=="files","Unknown backup encoding");
    require(p.at("source").at("device").is_boolean() && p.at("source").at("model").is_string() && p.at("source").at("serial").is_string(),"Invalid backup source identity");
    require(p.at("source").at("model").get_ref<const std::string&>().size()<=4096 && p.at("source").at("serial").get_ref<const std::string&>().size()<=4096,"Backup identity too large");
    require(p.at("segments").is_array() && !p.at("segments").empty() && p.at("segments").size()<=8192,"Invalid backup segment count");
    uint64_t total=0; size_t index=0;
    for(auto& item:p["segments"]) {
        uint64_t offset=decimal(item.at("offset")),length=decimal(item.at("length"));
        require(length>0 && length<=MaxMetadata && offset%b.sector==0 && length%b.sector==0 && offset<b.size && length<=b.size-offset,"Invalid backup segment bounds");
        require(decimal(item.at("first_lba"))==offset/b.sector && decimal(item.at("sectors"))==length/b.sector,"Inconsistent backup LBA/byte fields");
        total=add(total,length); require(total<=MaxMetadata,"Backup metadata exceeds 64 MiB"); Bytes data;
        if(encoding=="files") {
            auto name=item.at("file").get<std::string>();
            require(!directory.empty() && name==binName(index,offset/b.sector),"Invalid backup component filename");
            data=fileBytes(directory/fs::u8path(name),length); item.erase("file");
        } else data=unbase64(item.at("data").get<std::string>());
        require(data.size()==length && item.at("sha256")==sha256(data),"Backup segment size/SHA-256 mismatch");
        item["data"]=base64(data); b.ranges.push_back({offset,std::move(data)}); ++index;
    }
    p["encoding"]="base64";
    std::sort(b.ranges.begin(),b.ranges.end(),[](const auto& a,const auto& c){return a.offset<c.offset;});
    for(size_t i=1;i<b.ranges.size();++i)
        require(add(b.ranges[i-1].offset,b.ranges[i-1].data.size())<=b.ranges[i].offset,"Overlapping backup segments");
    LayoutInfo layout; std::vector<MetadataRange> expected;
    if(kind=="layout") {
        require(!p.contains("validation_layout"),"Layout backup cannot embed another layout");
        Disk memory(b.size,b.sector,b.ranges); b.parts=quietPartitions(memory,layout);
        require(layout.complete && layout.scheme==scheme,"Backup does not contain complete consistent partition metadata");
        expected=normalized(layout.metadata);
    } else {
        // До восстановления таблица могла быть повреждена. Области отката разрешаются
        // по вложенной ИСПРАВНОЙ разметке, но байты preimage не выдаются за исправную GPT.
        require(depth==0 && p.at("validation_layout").at("kind")=="layout","Rollback requires one valid reference layout");
        auto reference=validatePayload(p.at("validation_layout"),{},depth+1);
        require(reference.size==b.size && reference.sector==b.sector && reference.payload.at("scheme")==scheme,"Rollback reference geometry mismatch");
        for(const auto& r:reference.ranges) expected.push_back({r.offset,r.data.size()});
        b.parts=reference.parts; p["validation_layout"]=reference.payload;
    }
    require(expected.size()==b.ranges.size(),"Backup must contain exactly the allowed metadata ranges");
    for(size_t i=0;i<expected.size();++i)
        require(expected[i].offset==b.ranges[i].offset && expected[i].length==b.ranges[i].data.size(),"Backup includes non-metadata bytes or omits required sectors");
    b.payload=std::move(p); return b;
}
Backup loadBackup(const std::string& path) {
    auto file=fs::u8path(path); if(fs::is_directory(file)) file/="manifest.rawlayout.json";
    auto payload=readEnvelope(file); return validatePayload(std::move(payload),file.parent_path());
}
std::vector<DiskRange> readRanges(const Disk& d,const std::vector<MetadataRange>& meta) {
    std::vector<DiskRange> out;
    for(auto r:meta) { require(r.length<=MaxMetadata,"Metadata range too large"); out.push_back({r.offset,d.read(r.offset,static_cast<size_t>(r.length))}); }
    return out;
}
Backup capture(const Disk& d) {
    require(d.size()%d.sector()==0,"Backup requires a sector-aligned whole disk image");
    LayoutInfo layout; quietPartitions(d,layout);
    require(layout.complete,"A restorable GPT backup requires both valid matching copies; inspect the damaged copy first");
    auto ranges=readRanges(d,normalized(layout.metadata));
    LayoutInfo second; quietPartitions(d,second); auto again=readRanges(d,normalized(second.metadata));
    require(second.complete && second.scheme==layout.scheme && rawDigest(ranges)==rawDigest(again),"Partition metadata changed during capture");
    Json payload={{"kind","layout"},{"encoding","base64"},{"disk_size",std::to_string(d.size())},
        {"sector_size",d.sector()},{"scheme",layout.scheme},{"created_utc",now()},{"source",sourceInfo(d)},
        {"segments",segmentsJson(ranges,d.sector())}};
    return validatePayload(std::move(payload),{});
}
void summary(const Backup& b) {
    uint64_t count=0; for(const auto& r:b.ranges) count=add(count,r.data.size());
    std::cout<<"Backup kind: "<<b.payload.at("kind").get<std::string>()<<"\nScheme: "<<b.payload.at("scheme").get<std::string>()
      <<"\nDisk size: "<<b.size<<" bytes ("<<humanBytes(b.size)<<")\nLogical sector: "<<b.sector
      <<" bytes\nMetadata ranges: "<<b.ranges.size()<<"\nMetadata bytes: "<<count
      <<"\nPayload SHA-256: "<<sha256(b.payload.dump())<<'\n';
    for(const auto& p:b.parts) std::cout<<"Partition "<<p.number<<": first LBA="<<p.first<<", sectors="<<p.sectors<<'\n';
    if(b.payload.at("kind")=="rollback") std::cout<<"Partition listing describes the reference layout; saved preimage bytes may contain a damaged table\n";
}
void saveBackup(const Backup& b,const std::string& path,const std::string& format) {
    auto output=fs::u8path(path);
    if(format=="json") saveText(output,envelope(b.payload).dump(2)+"\n");
    else {
        require(format=="bin","Backup format must be json or bin");
        require(fs::create_directory(output),"BIN backup requires a new directory");
        auto payload=b.payload; payload["encoding"]="files";
        for(size_t i=0;i<b.ranges.size();++i) {
            auto& item=payload["segments"][i]; auto name=binName(i,b.ranges[i].offset/b.sector);
            saveNew(output/fs::u8path(name),b.ranges[i].data); item.erase("data"); item["file"]=name;
        }
        saveText(output/"manifest.rawlayout.json",envelope(payload).dump(2)+"\n");
        saveText(output/"README.txt","Raw disk partition metadata only. Files and MFT are not included.\nOffsets, geometry and SHA-256 are in manifest.rawlayout.json.\nUse diskinfo check-backup DIRECTORY before restore-plan.\n");
    }
    auto check=loadBackup(path); require(rawDigest(check.ranges)==rawDigest(b.ranges),"Saved backup failed reread verification");
}
void validateTarget(const Disk& d,const Backup& b) {
    require(d.size()==b.size && d.sector()==b.sector,"Restore requires an exact disk size and logical sector match");
    if(d.isDevice()) {
        auto actual=deviceDetails(d); const auto& original=b.payload.at("source");
        require(original.at("device").get<bool>(),"An image backup cannot be restored to a physical disk");
        auto serial=original.at("serial").get<std::string>(),model=original.at("model").get<std::string>();
        require(!serial.empty() && !actual.serial.empty() && serial==actual.serial && model==actual.model,"Physical restore requires the same hardware serial and model as the backup");
    }
    if(b.payload.at("scheme")=="MBR") {
        auto first=d.read(d.sector(),8),last=d.read(d.size()-d.sector(),8);
        require(std::string(first.begin(),first.end())!="EFI PART" && std::string(last.begin(),last.end())!="EFI PART","Cannot install MBR over existing GPT headers");
    }
}
std::vector<DiskRange> beforeBytes(const Disk& d,const Backup& b) {
    std::vector<DiskRange> out;
    for(const auto& r:b.ranges) out.push_back({r.offset,d.read(r.offset,r.data.size())}); return out;
}
std::string planToken(const Disk& d,const Backup& b,const std::vector<DiskRange>& before) {
    Json binding={{"target",d.path()},{"identity",d.identity()},{"disk_size",std::to_string(d.size())},{"sector",d.sector()},
                  {"device",d.isDevice()},{"source",sourceInfo(d)},{"before_sha256",rawDigest(before)},{"backup_sha256",sha256(b.payload.dump())}};
    return sha256(binding.dump());
}
void printPlan(const Disk& d,const Backup& b,const std::vector<DiskRange>& before) {
    std::cout<<"Target: "<<d.path()<<"\nTarget identity: "<<d.identity()<<"\nRestore scope: partition metadata only\n";
    for(size_t i=0;i<b.ranges.size();++i) {
        auto& r=b.ranges[i];
        std::cout<<"Range: offset="<<r.offset<<", length="<<r.data.size()<<", "<<(r.data==before[i].data?"unchanged":"will be replaced")<<'\n';
    }
    if(d.isDevice()) std::cout<<"Physical restore additionally requires an offline/unmounted, exclusive device; checked again on the writable handle\n";
    std::cout<<"No writes performed by restore-plan\nConfirmation token: "<<planToken(d,b,before)<<'\n';
}
void restore(Disk& d,const Backup& b,const std::string& confirm,const std::string& rollbackPath) {
    d.guardRestore(); validateTarget(d,b); auto before=beforeBytes(d,b);
    require(confirm==planToken(d,b,before),"Confirmation token mismatch: target, backup or metadata changed; run restore-plan again");
    Json rollback=b.payload; rollback["kind"]="rollback"; rollback["source"]=sourceInfo(d); rollback["created_utc"]=now();
    rollback["segments"]=segmentsJson(before,d.sector());
    // Для отката отката используем ту же исправную эталонную разметку, без рекурсии.
    rollback["validation_layout"]=b.payload.at("kind")=="layout"?b.payload:b.payload.at("validation_layout");
    auto journal=validatePayload(std::move(rollback),{});
    saveBackup(journal,rollbackPath,"json"); // fsync/FlushFileBuffers завершается ДО первой записи диска.
    require(rawDigest(beforeBytes(d,b))==rawDigest(before),"Target changed while saving rollback; no writes performed");
    bool attempted=false;
    try {
        // Резервные GPT/EBR пишутся раньше MBR/основного заголовка (обратный порядок адресов).
        for(auto it=b.ranges.rbegin();it!=b.ranges.rend();++it) { attempted=true; d.write(it->offset,it->data); }
        d.flush(); require(rawDigest(beforeBytes(d,b))==rawDigest(b.ranges),"Restored bytes failed reread verification");
    } catch(const std::exception& e) {
        bool returned=!attempted;
        if(attempted) try {
            for(auto it=before.rbegin();it!=before.rend();++it) d.write(it->offset,it->data);
            d.flush(); returned=rawDigest(beforeBytes(d,b))==rawDigest(before);
        } catch(...) { returned=false; }
        throw std::runtime_error(std::string(e.what())+(returned?"; original metadata restored/unchanged; ":"; automatic rollback incomplete; ")+"rollback file: "+rollbackPath);
    }
    std::cout<<"Restore complete: metadata flushed and verified by rereading\nRollback saved: "<<rollbackPath
      <<"\nPartition contents and MFT were not restored\n";
}
}

int backupCommand(const std::vector<std::string>& args) {
    require(args.size()>=3,"Missing backup path/source; use --help"); const auto& command=args[1];
    if(command=="check-backup") { require(args.size()==3,"check-backup takes one path"); summary(loadBackup(args[2])); std::cout<<"Backup validation: SHA-256, geometry, allowed ranges and partition metadata passed\n"; return 0; }
    std::map<std::string,std::string> options;
    for(size_t i=3;i<args.size();i+=2) {
        require(i+1<args.size(),"Missing backup option value"); auto key=args[i];
        bool accepted=key=="--sector-size" || (command=="backup"?(key=="--output" || key=="--format"):
            (key=="--backup" || (command=="restore" && (key=="--rollback" || key=="--confirm"))));
        require(accepted && options.emplace(key,args[i+1]).second,"Unknown/duplicate backup option: "+key);
    }
    uint32_t sector=0;
    if(options.count("--sector-size")) { auto n=decimal(options.at("--sector-size")); require(n>0 && n<=65536,"Invalid sector option"); sector=static_cast<uint32_t>(n); }
    if(command=="backup") {
        require(options.count("--output"),"backup requires --output PATH");
        auto format=options.count("--format")?options.at("--format"):"json";
        require(format=="json" || format=="bin","Backup format must be json or bin");
        Disk disk(args[2],sector); auto backup=capture(disk); saveBackup(backup,options.at("--output"),format); summary(backup);
        std::cout<<"Backup saved and verified: "<<options.at("--output")<<'\n'; return 0;
    }
    require(command=="restore-plan" || command=="restore","Unknown backup command");
    require(options.count("--backup"),"restore-plan/restore requires --backup PATH");
    auto backup=loadBackup(options.at("--backup"));
    if(command=="restore-plan") {
        Disk disk(args[2],sector); validateTarget(disk,backup); printPlan(disk,backup,beforeBytes(disk,backup)); return 0;
    }
    require(options.count("--rollback") && options.count("--confirm"),"restore requires --rollback NEW_FILE and --confirm TOKEN from restore-plan");
    Disk disk(args[2],sector,true); restore(disk,backup,options.at("--confirm"),options.at("--rollback")); return 0;
}
