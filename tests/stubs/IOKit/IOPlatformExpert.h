/* Stub: see IOKit/OSObject.h. */
#ifndef STUB_IOKIT_IOPLATFORMEXPERT_H
#define STUB_IOKIT_IOPLATFORMEXPERT_H
#include "IOKit/IOService.h"

class IOPlatformExpert : public IOService {
public:
    virtual bool init(OSDictionary *properties);
};

#endif
