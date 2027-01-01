// Interface language. The device help and interface are English.
#pragma once
#include <string>

namespace lang {
bool turkish();
void reload();                              // after the setting changed
const char* tr(const char* english);
}

#define T(s) lang::tr(s)
