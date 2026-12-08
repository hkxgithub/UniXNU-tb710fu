/* Stub: see IOKit/OSObject.h. */
#ifndef STUB_LIBKERN_CPP_OSDATA_H
#define STUB_LIBKERN_CPP_OSDATA_H
#include "IOKit/OSObject.h"

class OSData : public OSObject {
public:
    static OSMetaClass gMetaClass;
    static OSData *withBytes(const void *bytes, unsigned int length);
    const void *getBytesNoCopy() const;
    const void *getBytesNoCopy(unsigned int start, unsigned int length) const;
    unsigned int getLength() const;
    unsigned int getCapacity() const;
};

#endif
