#pragma once
#include "disk.hpp"
std::string sha256(const Bytes& bytes);
std::string sha256(const std::string& text);
std::string base64(const Bytes& bytes);
Bytes unbase64(const std::string& text);
