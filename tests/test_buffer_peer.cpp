#include "netlib/buffer.h"

netlib::Buffer makeBufferInOtherTranslationUnit(size_t initialSize) {
    return netlib::Buffer(initialSize);
}

void appendInOtherTranslationUnit(netlib::Buffer& buffer, const std::string& data) {
    buffer.append(data);
}

const size_t* bufferConstantInOtherTranslationUnit() {
    return &netlib::Buffer::kCheapPrepend;
}

ssize_t writeInOtherTranslationUnit(netlib::Buffer& buffer, int fd, int* savedErrno) {
    return buffer.writeFd(fd, savedErrno);
}

const char* crlfConstantInOtherTranslationUnit() {
    return &netlib::Buffer::kCRLF[0];
}

const char* findCRLFInOtherTranslationUnit(const netlib::Buffer& buffer) {
    return buffer.findCRLF();
}

const char* findCRLFInOtherTranslationUnit(const netlib::Buffer& buffer, const char* start) {
    return buffer.findCRLF(start);
}

void retrieveUntilInOtherTranslationUnit(netlib::Buffer& buffer, const char* end) {
    buffer.retrieveUntil(end);
}
