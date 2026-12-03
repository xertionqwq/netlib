#include "netlib/buffer.h"

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include "netlib/noncopyable.h"

using netlib::Buffer;

Buffer makeBufferInOtherTranslationUnit(size_t initialSize);
void appendInOtherTranslationUnit(Buffer& buffer, const std::string& data);
const size_t* bufferConstantInOtherTranslationUnit();
ssize_t writeInOtherTranslationUnit(Buffer& buffer, int fd, int* savedErrno);
const char* crlfConstantInOtherTranslationUnit();
const char* findCRLFInOtherTranslationUnit(const Buffer& buffer);
const char* findCRLFInOtherTranslationUnit(const Buffer& buffer, const char* start);
void retrieveUntilInOtherTranslationUnit(Buffer& buffer, const char* end);

namespace {
int watchedWriteFd = -1;
int nextWriteError = 0;
int watchedWriteCalls = 0;
}

// 仅向指定 fd 注入一次错误，其余写入均进入真实的 write。
extern "C" ssize_t __real_write(int, const void*, size_t);
extern "C" ssize_t __wrap_write(int fd, const void* data, size_t length) {
    if (watchedWriteFd >= 0 && fd == watchedWriteFd) {
        ++watchedWriteCalls;
        if (nextWriteError != 0) {
            errno = nextWriteError;
            nextWriteError = 0;
            return -1;
        }
    }
    return __real_write(fd, data, length);
}

static void check(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "test_buffer failed: " << message << '\n';
        std::exit(EXIT_FAILURE);
    }
}

static void checkContent(const Buffer& buffer, const std::string& expected) {
    check(buffer.readableBytes() == expected.size(), "incorrect readable length");
    check(std::string(buffer.peek(), buffer.readableBytes()) == expected,
          "buffer contents changed or arrived out of order");
}

static std::string pattern(size_t size) {
    std::string data(size, '\0');
    for (size_t i = 0; i < size; ++i)
        data[i] = static_cast<char>('!' + i % 83);
    return data;
}

class Pipe : private netlib::Noncopyable {
public:
    Pipe() {
        check(::pipe2(fds_, O_NONBLOCK | O_CLOEXEC) == 0, "pipe2 failed");
    }
    ~Pipe() {
        ::close(fds_[0]);
        if (fds_[1] >= 0)
            ::close(fds_[1]);
    }
    int reader() const { return fds_[0]; }
    int writer() const { return fds_[1]; }
    void closeWriter() {
        check(::close(fds_[1]) == 0, "closing writer failed");
        fds_[1] = -1;
    }
private:
    int fds_[2];
};

static void writeBytes(int fd, const std::string& data) {
    size_t offset = 0;
    while (offset < data.size()) {
        const ssize_t n = ::write(fd, data.data() + offset, data.size() - offset);
        if (n < 0 && errno == EINTR)
            continue;
        check(n > 0, "writing pipe data failed");
        offset += static_cast<size_t>(n);
    }
}

static std::string readBytes(int fd, size_t length) {
    std::string result(length, '\0');
    size_t offset = 0;
    while (offset < length) {
        const ssize_t n = ::read(fd, result.data() + offset, length - offset);
        if (n < 0 && errno == EINTR)
            continue;
        check(n > 0, "reading written pipe data failed");
        offset += static_cast<size_t>(n);
    }
    return result;
}

static size_t pipeCapacity(const Pipe& pipe) {
    const int capacity = ::fcntl(pipe.writer(), F_GETPIPE_SZ);
    check(capacity > 0, "querying pipe capacity failed");
    return static_cast<size_t>(capacity);
}

template <typename Callback>
static void expectAbort(Callback callback) {
    const pid_t child = ::fork();
    check(child >= 0, "fork failed");
    if (child == 0) {
        const rlimit limit{0, 0};
        if (::setrlimit(RLIMIT_CORE, &limit) != 0 ||
            std::freopen("/dev/null", "w", stderr) == nullptr)
            ::_exit(2);
        callback();
        ::_exit(0);
    }
    int status = 0;
    pid_t waited;
    do {
        waited = ::waitpid(child, &status, 0);
    } while (waited < 0 && errno == EINTR);
    check(waited == child, "waitpid failed");
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT,
          "invalid input did not trigger a persistent assertion");
}

static void test_initial_sizes_and_strings() {
    for (size_t size : {size_t{0}, size_t{1}, size_t{16}, Buffer::kInitialSize, size_t{4096}}) {
        Buffer buffer(size);
        check(buffer.readableBytes() == 0 && buffer.writableBytes() == size &&
              buffer.prependableBytes() == Buffer::kCheapPrepend,
              "custom initial size was not respected");
        check(buffer.retrieveAllAsString().empty(), "empty retrieval returned data");
        buffer.append(nullptr, 0);
        const std::string binary("a\0bc", 4);
        buffer.append(binary);
        check(buffer.retrieveAsString(2) == binary.substr(0, 2), "partial binary retrieval failed");
        checkContent(buffer, binary.substr(2));
        check(buffer.retrieveAllAsString() == binary.substr(2), "full retrieval failed");
        check(buffer.readableBytes() == 0 &&
              buffer.prependableBytes() == Buffer::kCheapPrepend,
              "full retrieval did not reset the read position");
    }
}

static void test_compaction_and_growth() {
    Buffer buffer(16);
    const std::string data = pattern(16);
    buffer.append(data);
    const char* initial = buffer.peek();
    buffer.retrieve(8);
    buffer.append("tail", 4);
    check(buffer.peek() == initial, "consumed space was not reclaimed in place");
    checkContent(buffer, data.substr(8) + "tail");

    const std::string extra = pattern(4096);
    buffer.append(extra);
    checkContent(buffer, data.substr(8) + "tail" + extra);
    buffer.retrieveAll();
    buffer.append("reuse", 5);
    checkContent(buffer, "reuse");
}

static void test_self_append() {
    Buffer spare(64);
    spare.append("abcdef", 6);
    spare.append(spare.peek() + 1, 3);
    checkContent(spare, "abcdefbcd");

    Buffer compact(16);
    const std::string data = pattern(16);
    compact.append(data);
    compact.retrieve(4);
    compact.append(compact.peek() + 1, 3);
    checkContent(compact, data.substr(4) + data.substr(5, 3));

    Buffer grow(8);
    grow.append("abcdefgh", 8);
    grow.append(grow.peek() + 1, 6);
    checkContent(grow, "abcdefghbcdefg");
}

static void test_find_crlf() {
    Buffer buffer(0);
    check(buffer.findCRLF() == nullptr && buffer.findCRLF(buffer.peek()) == nullptr,
          "empty buffer reported a CRLF");
    buffer.retrieveUntil(buffer.peek());
    for (const char* incomplete : {"\r", "\n", "\n\r"}) {
        buffer.append(incomplete);
        check(buffer.findCRLF() == nullptr, "isolated newline bytes matched a CRLF");
        checkContent(buffer, incomplete);
        buffer.retrieveAll();
    }

    buffer.append("split\r", 6);
    check(buffer.findCRLF() == nullptr, "trailing CR matched before LF was appended");
    buffer.append("\n", 1);
    check(findCRLFInOtherTranslationUnit(buffer) == buffer.peek() + 5,
          "CRLF split across append calls was missed");
    checkContent(buffer, "split\r\n");
}

static void test_retrieve_crlf_lines() {
    Buffer buffer;
    const std::string binaryLine("a\rb\0c", 5);
    const std::string body("bo\0dy", 5);
    const std::string data = "\r\n" + binaryLine + "\r\nlast\r\n" + body;
    buffer.append(data);
    const char* first = buffer.peek();
    const char* end = first + buffer.readableBytes();

    check(buffer.findCRLF() == first, "leading empty line was missed");
    check(findCRLFInOtherTranslationUnit(buffer, first + 1) == first + 2 + binaryLine.size(),
          "search from the middle matched an earlier CRLF or missed the next line");
    check(buffer.findCRLF(end) == nullptr, "search at the write boundary matched a CRLF");
    buffer.retrieveUntil(first);
    checkContent(buffer, data);

    retrieveUntilInOtherTranslationUnit(buffer, first + 2);
    const char* crlf = buffer.findCRLF();
    check(crlf == buffer.peek() + binaryLine.size() && std::string(buffer.peek(), crlf) == binaryLine,
          "binary line was cut at an isolated CR or embedded NUL");
    buffer.retrieveUntil(crlf + 2);
    crlf = buffer.findCRLF();
    check(crlf == buffer.peek() + 4 && std::string(buffer.peek(), crlf) == "last",
          "consuming one line did not leave the next line intact");
    buffer.retrieveUntil(crlf + 2);
    checkContent(buffer, body);
    check(buffer.findCRLF() == nullptr, "unread body was mistaken for a line");
    buffer.retrieveUntil(end);
    check(buffer.readableBytes() == 0 && buffer.prependableBytes() == Buffer::kCheapPrepend,
          "consuming through the write boundary did not reset the buffer");
}

static void test_read_fd() {
    for (size_t size : {size_t{0}, size_t{16}, size_t{65536 + 8}}) {
        Pipe pipe;
        Buffer buffer(size);
        buffer.append("old", 3);
        const std::string data = pattern(2048);
        writeBytes(pipe.writer(), data);
        int savedErrno = 123;
        const ssize_t n = buffer.readFd(pipe.reader(), &savedErrno);
        check(n == static_cast<ssize_t>(data.size()), "readv returned an incorrect byte count");
        check(savedErrno == 123, "successful read modified the error output");
        checkContent(buffer, "old" + data);

        pipe.closeWriter();
        check(buffer.readFd(pipe.reader(), &savedErrno) == 0, "closed writer did not produce EOF");
        checkContent(buffer, "old" + data);
    }
}

static void test_read_errors_and_preconditions() {
    Pipe pipe;
    Buffer buffer;
    buffer.append("keep", 4);
    int savedErrno = 0;
    check(buffer.readFd(pipe.reader(), &savedErrno) == -1 &&
          (savedErrno == EAGAIN || savedErrno == EWOULDBLOCK),
          "empty nonblocking pipe did not report EAGAIN");
    checkContent(buffer, "keep");
    check(buffer.readFd(-1, &savedErrno) == -1 && savedErrno == EBADF,
          "invalid fd did not preserve EBADF");
    checkContent(buffer, "keep");

    writeBytes(pipe.writer(), "x");
    expectAbort([&] { buffer.readFd(pipe.reader(), nullptr); });
    char byte = '\0';
    check(::read(pipe.reader(), &byte, 1) == 1 && byte == 'x',
          "readFd consumed input before validating its error output");
}

static void test_write_fd() {
    for (size_t size : {size_t{0}, size_t{32}}) {
        Pipe pipe;
        Buffer buffer(size);
        const std::string binary("a\0b\xff\n", 5);
        buffer.append("skip", 4);
        buffer.append(binary);
        buffer.retrieve(4); // 确认 writeFd 从当前可读位置写出，不包含已消费数据。
        int savedErrno = 123;
        check(buffer.writeFd(pipe.writer(), &savedErrno) == static_cast<ssize_t>(binary.size()),
              "writeFd did not report the bytes written");
        check(savedErrno == 123, "successful write changed the error output");
        check(readBytes(pipe.reader(), binary.size()) == binary, "writeFd corrupted binary data");
        check(buffer.readableBytes() == 0 && buffer.prependableBytes() == Buffer::kCheapPrepend,
              "complete write did not consume data and reset indices");

        check(buffer.writeFd(pipe.writer(), &savedErrno) == 0 && savedErrno == 123,
              "empty write changed the error output or returned a nonzero count");
        char byte;
        check(::read(pipe.reader(), &byte, 1) == -1 && (errno == EAGAIN || errno == EWOULDBLOCK),
              "empty write produced unexpected data");
        buffer.append("reuse", 5);
        check(writeInOtherTranslationUnit(buffer, pipe.writer(), &savedErrno) == 5 &&
              savedErrno == 123 && buffer.readableBytes() == 0 &&
              readBytes(pipe.reader(), 5) == "reuse", "cross-translation-unit write or reuse failed");
    }
}

static void test_partial_write_and_resume() {
    Pipe pipe;
    const size_t capacity = pipeCapacity(pipe);
    const std::string data = pattern(capacity * 2 + 17);
    Buffer buffer;
    buffer.append("skip", 4);
    buffer.append(data);
    buffer.retrieve(4);
    const char* initial = buffer.peek();
    int savedErrno = 123;
    const ssize_t first = buffer.writeFd(pipe.writer(), &savedErrno);
    check(first > 0 && static_cast<size_t>(first) < data.size(),
          "nonblocking pipe did not produce a real partial write");
    size_t consumed = static_cast<size_t>(first);
    check(savedErrno == 123 && buffer.peek() == initial + consumed,
          "partial write changed error output or consumed an incorrect prefix");
    checkContent(buffer, data.substr(consumed));
    std::string received = readBytes(pipe.reader(), consumed);
    while (buffer.readableBytes() > 0) {
        const ssize_t n = writeInOtherTranslationUnit(buffer, pipe.writer(), &savedErrno);
        check(n > 0 && savedErrno == 123, "resumed write failed on a drained pipe");
        consumed += static_cast<size_t>(n);
        checkContent(buffer, data.substr(consumed));
        received += readBytes(pipe.reader(), static_cast<size_t>(n));
    }
    check(received == data && buffer.prependableBytes() == Buffer::kCheapPrepend,
          "partial writes lost, duplicated, or reordered bytes");
}

static void test_write_errors_and_preconditions() {
    Pipe pipe;
    const std::string filler = pattern(pipeCapacity(pipe));
    writeBytes(pipe.writer(), filler);
    Buffer buffer;
    buffer.append("keep", 4);
    const char* initial = buffer.peek();
    const size_t writable = buffer.writableBytes();
    int savedErrno = 0;
    check(buffer.writeFd(pipe.writer(), &savedErrno) == -1 &&
          (savedErrno == EAGAIN || savedErrno == EWOULDBLOCK),
          "full nonblocking pipe did not preserve EAGAIN");
    checkContent(buffer, "keep");
    check(buffer.peek() == initial && buffer.writableBytes() == writable,
          "failed write advanced buffer indices");
    check(buffer.writeFd(-1, &savedErrno) == -1 && savedErrno == EBADF,
          "invalid write fd did not preserve EBADF");
    checkContent(buffer, "keep");
    check(readBytes(pipe.reader(), filler.size()) == filler, "failed write modified pipe contents");
    savedErrno = 123;
    check(buffer.writeFd(pipe.writer(), &savedErrno) == 4 && savedErrno == 123 &&
          buffer.readableBytes() == 0 && readBytes(pipe.reader(), 4) == "keep",
          "write did not recover after EAGAIN");

    buffer.append("guard", 5);
    expectAbort([&] { buffer.writeFd(pipe.writer(), nullptr); });
    char byte;
    check(::read(pipe.reader(), &byte, 1) == -1 && (errno == EAGAIN || errno == EWOULDBLOCK),
          "writeFd changed the pipe before validating its error output");
    checkContent(buffer, "guard");
}

static void test_interrupted_write_preserves_data() {
    for (int error : {EINTR, EIO}) {
        Pipe pipe;
        Buffer buffer;
        const std::string binary("keep\0data", 9);
        buffer.append(binary);
        watchedWriteFd = pipe.writer();
        watchedWriteCalls = 0;
        nextWriteError = error;
        int savedErrno = 0;
        check(buffer.writeFd(pipe.writer(), &savedErrno) == -1 && savedErrno == error &&
              nextWriteError == 0 && watchedWriteCalls == 1,
              "writeFd retried or lost an injected write error");
        checkContent(buffer, binary);
        char byte;
        check(::read(pipe.reader(), &byte, 1) == -1 && (errno == EAGAIN || errno == EWOULDBLOCK),
              "failed write unexpectedly produced data");
        savedErrno = 123;
        check(writeInOtherTranslationUnit(buffer, pipe.writer(), &savedErrno) ==
                  static_cast<ssize_t>(binary.size()) && savedErrno == 123 &&
              watchedWriteCalls == 2 && buffer.readableBytes() == 0,
              "caller retry did not consume the original data exactly once");
        check(readBytes(pipe.reader(), binary.size()) == binary, "caller retry corrupted data");
        watchedWriteFd = -1;
    }
}

static void test_persistent_bounds_checks() {
    expectAbort([] { Buffer buffer; buffer.retrieve(1); });
    expectAbort([] { Buffer buffer; buffer.retrieveAsString(1); });
    expectAbort([] { Buffer buffer(0); buffer.hasWritten(1); });
    expectAbort([] { Buffer buffer; buffer.append(nullptr, 1); });
    expectAbort([] {
        Buffer buffer;
        buffer.append("abc", 3);
        buffer.append(buffer.peek() + 1, 3);
    });
    expectAbort([] {
        Buffer buffer;
        buffer.append(buffer.peek() - 1, 1);
    });

    Buffer buffer(16);
    buffer.append("abc", 3);
    buffer.retrieve(1);
    const char* end = buffer.peek() + buffer.readableBytes();
    const char unrelated = '\0';
    for (const char* invalid : {buffer.peek() - 1, end + 1, &unrelated}) {
        expectAbort([&] { (void)buffer.findCRLF(invalid); });
        expectAbort([&] { buffer.retrieveUntil(invalid); });
    }
}

static void test_oversized_requests() {
    bool rejected = false;
    try {
        Buffer buffer(std::numeric_limits<size_t>::max());
    } catch (const std::length_error&) {
        rejected = true;
    }
    check(rejected, "initial size overflow was not rejected");

    Buffer buffer;
    buffer.append("keep", 4);
    rejected = false;
    try {
        buffer.ensureWritableBytes(std::numeric_limits<size_t>::max());
    } catch (const std::length_error&) {
        rejected = true;
    }
    check(rejected, "growth size overflow was not rejected");
    checkContent(buffer, "keep");
}

static void test_copy_and_multiple_translation_units() {
    auto buffer = makeBufferInOtherTranslationUnit(32);
    appendInOtherTranslationUnit(buffer, "original");
    Buffer copy = buffer;
    copy.retrieve(3);
    copy.append("!", 1);
    checkContent(buffer, "original");
    checkContent(copy, "ginal!");
    check(bufferConstantInOtherTranslationUnit() == &Buffer::kCheapPrepend,
          "constexpr constant has different addresses across translation units");
    check(crlfConstantInOtherTranslationUnit() == &Buffer::kCRLF[0],
          "CRLF constant has different addresses across translation units");
}

int main() {
    test_initial_sizes_and_strings();
    test_compaction_and_growth();
    test_self_append();
    test_find_crlf();
    test_retrieve_crlf_lines();
    test_read_fd();
    test_read_errors_and_preconditions();
    test_write_fd();
    test_partial_write_and_resume();
    test_write_errors_and_preconditions();
    test_interrupted_write_preserves_data();
    test_persistent_bounds_checks();
    test_oversized_requests();
    test_copy_and_multiple_translation_units();
    std::cout << "test_buffer: all passed\n";
    return 0;
}
