#ifndef YORK_PLATFORM_CRASH_REPORT_HXX
#define YORK_PLATFORM_CRASH_REPORT_HXX

#include <string>

namespace york::platform {
    // From here on a program that dies says where: a line for the fault or
    // the error nobody caught, and the calls that led to it as module+offset
    // (addr2line turns them into lines), to stderr and to "<program>.crash.txt"
    // beside the program. Faults only on Windows; elsewhere the system's own
    // reports have them.
    void reportCrashes();
    // The same report for something the program found out itself, such as a GPU
    // the driver has reset. Only the first one is written.
    void reportCrash(const std::string &what);
}

#endif
