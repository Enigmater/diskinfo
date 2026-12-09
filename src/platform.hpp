#pragma once
#include "disk.hpp"
#include <optional>
#include <utility>

// Данные ОС дополняют разбор байтов, но не подменяют его и не применяются к образам.
struct DeviceDetails {
    std::string model,serial;
    std::optional<bool> removable;
};
struct OsVolume {
    uint64_t offset=0,length=0;
    std::vector<std::pair<std::string,std::string>> fields;
};
struct OsPartition { unsigned number=0; uint64_t offset=0,length=0; };
DeviceDetails deviceDetails(const Disk& disk);
void printDeviceDetails(const Disk& disk);
std::vector<OsVolume> osVolumes(const Disk& disk);
void printOsVolumes(const Disk& disk,const Partition& part,const std::vector<OsVolume>& volumes);
void verifySystemLayout(const Disk& disk,const std::vector<Partition>& raw,const LayoutInfo& layout);
