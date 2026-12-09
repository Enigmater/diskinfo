// Точка входа: параметры CLI, выбор раздела и границы обработки ошибок.
#include "disk.hpp"
#include "platform.hpp"
#include "backup.hpp"
#include <iostream>
#include <algorithm>
#ifdef _WIN32
#include <windows.h>
#endif
namespace {
void usage() {
    std::cout<<"diskinfo - read-only MBR/GPT, NTFS/MFT and ext4 inspector\n"
      <<"Usage:\n  diskinfo list\n  diskinfo inspect SOURCE [--sector-size N] [--partition N]\n"
      <<"  diskinfo probe SOURCE [--sector-size N]\n"
      <<"  diskinfo verify DEVICE [--sector-size N]\n"
      <<"  diskinfo mft SOURCE --partition N [--start N] [--limit N] [--sector-size N]\n"
      <<"  diskinfo backup SOURCE --output NEW_PATH [--format json|bin] [--sector-size N]\n"
      <<"  diskinfo check-backup PATH\n"
      <<"  diskinfo restore-plan TARGET --backup PATH [--sector-size N]\n"
      <<"  diskinfo restore TARGET --backup PATH --rollback NEW_JSON --confirm TOKEN [--sector-size N]\n"
      <<"SOURCE: whole-disk image or device (e.g. /dev/sdb or \\\\.\\PhysicalDrive1).\n"
      <<"Image sector size defaults to 512; device geometry is queried from the OS.\n";
}
uint64_t number(const std::string& s) {
    // Не принимаем знак, пробелы и суффиксы: номера и размеры задаются десятичными цифрами.
    require(!s.empty() && std::all_of(s.begin(),s.end(),[](char c){return c>='0' && c<='9';}),"Expected unsigned decimal number");
    size_t used=0; auto n=std::stoull(s,&used); require(used==s.size(),"Invalid number"); return n;
}
int run(const std::vector<std::string>& args) {
    if(args.size()==1 || (args.size()==2 && (args[1]=="--help" || args[1]=="-h"))) { usage(); return 0; }
    auto command=args[1];
    if(command=="list") { require(args.size()==2,"list takes no arguments"); listDisks(); return 0; }
    if(command=="backup" || command=="check-backup" || command=="restore-plan" || command=="restore") return backupCommand(args);
    require(command=="inspect" || command=="mft" || command=="probe" || command=="verify","Unknown command; use --help");
    require(args.size()>=3,"Missing source; use --help");
    // Отдельные флаги позволяют отличить значение по умолчанию от повторённой опции.
    uint32_t sector=0; uint64_t selected=0,start=0,limit=20; bool setPartition=false,setSector=false,setStart=false,setLimit=false;
    for(size_t i=3;i<args.size();i+=2) {
        require(i+1<args.size(),"Missing option value"); const auto& key=args[i]; auto val=number(args[i+1]);
        if(key=="--sector-size") { require(!setSector && val<=65536,"Invalid/duplicate sector option"); sector=static_cast<uint32_t>(val); require(sector>0,"Sector size cannot be zero"); setSector=true; }
        else if(key=="--partition") { require(command!="probe" && command!="verify" && !setPartition && val>0 && val<=UINT32_MAX,"Invalid/duplicate partition option"); selected=val; setPartition=true; }
        else if(key=="--start") { require(command=="mft" && !setStart,"Invalid/duplicate start option"); start=val; setStart=true; }
        else if(key=="--limit") { require(command=="mft" && !setLimit && val>0 && val<=100000,"Limit must be 1..100000"); limit=val; setLimit=true; }
        else throw std::runtime_error("Unknown option: "+key);
    }
    require(command!="mft" || setPartition,"mft requires --partition N");
    Disk disk(args[2],sector);
    std::cout<<"Source: "<<args[2]<<"\nSource type: "<<(disk.isDevice()?"physical/block device":"disk image")
      <<"\nAccess: read-only\nSize: "<<disk.size()<<" bytes\nLogical sector: "<<disk.sector()<<" bytes\n";
    std::cout<<"Human-readable size: "<<humanBytes(disk.size())<<'\n';
    if(disk.physicalSector()) std::cout<<"Physical sector: "<<disk.physicalSector()<<" bytes\n";
    try { printDeviceDetails(disk); } catch(const std::exception& e) { std::cout<<"Device details unavailable: "<<e.what()<<'\n'; }
    if(command=="probe") {
        // Проверка доступа не зависит от наличия MBR/GPT или поддерживаемой ФС.
        // При неполном последнем секторе файла читаем последний полный сектор.
        require(disk.size()>=disk.sector(),"Source is smaller than one logical sector");
        auto first=disk.read(0,disk.sector());
        uint64_t lastLba=disk.size()/disk.sector()-1;
        auto last=disk.read(mul(lastLba,disk.sector()),disk.sector());
        std::cout<<"First sector: readable; CRC32=0x"<<hex(crc32(first),8)
          <<"\nLast full sector (LBA "<<lastLba<<"): readable; CRC32=0x"<<hex(crc32(last),8)
          <<"\nMBR signature: "<<(le(first,510,2)==0xaa55?"55 AA":"absent")<<'\n';
        return 0;
    }
    // MBR/GPT разбирается один раз; фильтр --partition сохраняет исходную нумерацию.
    LayoutInfo layout; auto parts=partitions(disk,&layout);
    if(command=="verify") { verifySystemLayout(disk,parts,layout); return 0; }
    std::vector<OsVolume> volumes;
    try { volumes=osVolumes(disk); } catch(const std::exception& e) { std::cout<<"OS volume details unavailable: "<<e.what()<<'\n'; }
    if(setPartition) require(std::any_of(parts.begin(),parts.end(),[&](const auto& p){return p.number==selected;}),"Partition not found");
    bool failed=false;
    for(const auto& p:parts) {
        if(setPartition && p.number!=selected) continue;
        std::cout<<"\nPartition "<<p.number<<"\n  Type: "<<p.type<<"\n  Name: "<<p.name
          <<"\n  First LBA: "<<p.first<<"\n  Sectors: "<<p.sectors<<"\n  Disk offset: "<<mul(p.first,disk.sector())
          <<" bytes\n  Size: "<<mul(p.sectors,disk.sector())<<" bytes\n  MBR bootable: "<<(p.bootable?"yes":"no / not applicable")<<'\n';
        std::cout<<"  Last LBA (inclusive): "<<add(p.first,p.sectors)-1
          <<"\n  Last byte (inclusive): "<<mul(add(p.first,p.sectors),disk.sector())-1
          <<"\n  Human-readable size: "<<humanBytes(mul(p.sectors,disk.sector()))<<'\n';
        // Ошибку одного раздела запоминаем, но продолжаем анализ остальных.
        try { if(command=="mft") showMft(disk,p,start,limit); else inspectFs(disk,p); }
        catch(const std::exception& e) { failed=true; std::cerr<<"Partition "<<p.number<<" ERROR: "<<e.what()<<'\n'; }
        printOsVolumes(disk,p,volumes);
    }
    if(parts.empty()) std::cout<<"No data partitions\n";
    return failed?1:0;
}
}
#ifdef _WIN32
int wmain(int argc,wchar_t** argv) {
    // Unicode-точка входа сохраняет кириллицу в путях. Дальше обе ОС используют UTF-8.
    SetConsoleOutputCP(CP_UTF8);
    std::vector<std::string> args;
    for(int i=0;i<argc;++i) {
        int n=WideCharToMultiByte(CP_UTF8,0,argv[i],-1,nullptr,0,nullptr,nullptr);
        if(n<=0) return 1;
        std::string s(static_cast<size_t>(n),'\0'); WideCharToMultiByte(CP_UTF8,0,argv[i],-1,s.data(),n,nullptr,nullptr); s.pop_back(); args.push_back(s);
    }
#else
int main(int argc,char** argv) {
    std::vector<std::string> args(argv,argv+argc);
#endif
    // Ошибки открытия источника и разметки завершают команду с ненулевым кодом.
    try { return run(args); } catch(const std::exception& e) { std::cerr<<"ERROR: "<<e.what()<<'\n'; return 1; }
}
