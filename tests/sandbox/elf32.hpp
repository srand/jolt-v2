// Tiny static 32-bit programs for the tests of SANDBOX-010: an i386 one
// that uses the system calls a job's sandbox checks, and an ARM one that
// prints a line, each one ELF header, one loadable segment and the code
// after them. Neither needs a 32-bit toolchain: the code is carried here as
// bytes.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace jolt::testing {

namespace elf32detail {

inline void put16(std::string& o, std::uint16_t v) {
    o += static_cast<char>(v & 0xff);
    o += static_cast<char>(v >> 8);
}
inline void put32(std::string& o, std::uint32_t v) {
    put16(o, static_cast<std::uint16_t>(v & 0xffff));
    put16(o, static_cast<std::uint16_t>(v >> 16));
}

}  // namespace elf32detail

// A static little-endian ELF32 executable of machine (EM_386 3, EM_ARM 40)
// whose code, loaded at base + 84 (after the ELF header and the program
// header), is where it starts.
inline std::string Elf32Program(std::uint16_t machine, std::uint32_t flags, std::uint32_t base, std::string_view code) {
    using namespace elf32detail;
    constexpr std::uint32_t headers = 52 + 32;
    std::string o = std::string("\x7f" "ELF\x01\x01\x01", 7) + std::string(9, '\0');
    put16(o, 2);              // e_type: ET_EXEC
    put16(o, machine);        // e_machine
    put32(o, 1);              // e_version
    put32(o, base + headers);  // e_entry
    put32(o, 52);             // e_phoff
    put32(o, 0);              // e_shoff
    put32(o, flags);          // e_flags
    put16(o, 52);             // e_ehsize
    put16(o, 32);             // e_phentsize
    put16(o, 1);              // e_phnum
    put16(o, 0);              // e_shentsize
    put16(o, 0);              // e_shnum
    put16(o, 0);              // e_shstrndx
    const std::uint32_t size = headers + static_cast<std::uint32_t>(code.size());
    put32(o, 1);       // p_type: PT_LOAD
    put32(o, 0);       // p_offset
    put32(o, base);    // p_vaddr
    put32(o, base);    // p_paddr
    put32(o, size);    // p_filesz
    put32(o, size);    // p_memsz
    put32(o, 7);       // p_flags: read, write, execute
    put32(o, 0x1000);  // p_align
    o += code;
    return o;
}

// An i386 program that makes its calls with int 0x80, by its number of
// arguments: none, it prints "hello"; a path, it opens it and prints
// "found" or "missing"; 2, 3 or 4 arguments, it connects to
// 93.184.216.34:80 through socketcall (SYS_CONNECT), or sends a UDP
// datagram there through socketcall's SYS_SENDTO or SYS_SENDMSG (with a
// 32-bit msghdr); 5, it connects there with the call connect (362); and it
// prints "connected" or "sent", or "unreachable". It first calls brk, as a
// C library's start does. Assembled with as --32 and linked at 0x08048054
// from:
//
//   _start: brk(0); argc 1: write "hello"; 2: open(argv[1], O_RDONLY) ...
//   sa:     .byte 2, 0, 0, 80, 93, 184, 216, 34, 0 x 8   (sockaddr_in)
//   iov:    .long msg_hello, 1
//   mh:     .long sa, 16, iov, 1, 0, 0, 0                (compat_msghdr)
inline std::string I386Program() {
    static constexpr char code[] =
        "\xb8\x2d\x00\x00\x00\x31\xdb\xcd\x80\x8b\x04\x24\x83\xf8\x02\x74"
        "\x2f\x83\xf8\x03\x74\x74\x83\xf8\x04\x0f\x84\x8d\x00\x00\x00\x83"
        "\xf8\x05\x0f\x84\xaf\x00\x00\x00\x83\xf8\x06\x0f\x84\xc8\x00\x00"
        "\x00\xb9\xe0\x81\x04\x08\xba\x06\x00\x00\x00\xe9\x02\x01\x00\x00"
        "\x8b\x5c\x24\x08\xb8\x05\x00\x00\x00\x31\xc9\x31\xd2\xcd\x80\x85"
        "\xc0\x78\x0f\xb9\xe6\x81\x04\x08\xba\x06\x00\x00\x00\xe9\xe0\x00"
        "\x00\x00\xb9\xec\x81\x04\x08\xba\x08\x00\x00\x00\xe9\xd1\x00\x00"
        "\x00\x6a\x00\x57\x6a\x02\x89\xe1\xbb\x01\x00\x00\x00\xb8\x66\x00"
        "\x00\x00\xcd\x80\x83\xc4\x0c\x89\xc6\xc3\xbf\x01\x00\x00\x00\xe8"
        "\xdd\xff\xff\xff\x6a\x10\x68\xac\x81\x04\x08\x56\x89\xe1\xbb\x03"
        "\x00\x00\x00\xb8\x66\x00\x00\x00\xcd\x80\xeb\x6c\xbf\x02\x00\x00"
        "\x00\xe8\xbb\xff\xff\xff\x6a\x10\x68\xac\x81\x04\x08\x6a\x00\x6a"
        "\x01\x68\xe0\x81\x04\x08\x56\x89\xe1\xbb\x0b\x00\x00\x00\xb8\x66"
        "\x00\x00\x00\xcd\x80\xeb\x51\xbf\x02\x00\x00\x00\xe8\x90\xff\xff"
        "\xff\x6a\x00\x68\xc4\x81\x04\x08\x56\x89\xe1\xbb\x10\x00\x00\x00"
        "\xb8\x66\x00\x00\x00\xcd\x80\xeb\x2f\xbf\x01\x00\x00\x00\xe8\x6e"
        "\xff\xff\xff\x89\xf3\xb9\xac\x81\x04\x08\xba\x10\x00\x00\x00\xb8"
        "\x6a\x01\x00\x00\xcd\x80\xeb\x00\x85\xc0\x78\x1c\xb9\xf4\x81\x04"
        "\x08\xba\x0a\x00\x00\x00\xeb\x1a\x85\xc0\x78\x0c\xb9\xfe\x81\x04"
        "\x08\xba\x05\x00\x00\x00\xeb\x0a\xb9\x03\x82\x04\x08\xba\x0c\x00"
        "\x00\x00\xb8\x04\x00\x00\x00\xbb\x01\x00\x00\x00\xcd\x80\xb8\x01"
        "\x00\x00\x00\x31\xdb\xcd\x80\x90\x02\x00\x00\x50\x5d\xb8\xd8\x22"
        "\x00\x00\x00\x00\x00\x00\x00\x00\xe0\x81\x04\x08\x01\x00\x00\x00"
        "\xac\x81\x04\x08\x10\x00\x00\x00\xbc\x81\x04\x08\x01\x00\x00\x00"
        "\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x68\x65\x6c\x6c"
        "\x6f\x0a\x66\x6f\x75\x6e\x64\x0a\x6d\x69\x73\x73\x69\x6e\x67\x0a"
        "\x63\x6f\x6e\x6e\x65\x63\x74\x65\x64\x0a\x73\x65\x6e\x74\x0a\x75"
        "\x6e\x72\x65\x61\x63\x68\x61\x62\x6c\x65\x0a";
    return Elf32Program(3, 0, 0x08048000, std::string_view(code, sizeof code - 1));
}

// An ARM (EABI 5) program that prints "hello arm" and exits with 0:
//
//   mov r0, #1; add r1, pc, #20; mov r2, #10; mov r7, #4; svc 0   (write)
//   mov r0, #0; mov r7, #1; svc 0                                 (exit)
//   .ascii "hello arm\n"
inline std::string ArmProgram() {
    static constexpr char code[] =
        "\x01\x00\xa0\xe3\x14\x10\x8f\xe2\x0a\x20\xa0\xe3\x04\x70\xa0\xe3"
        "\x00\x00\x00\xef\x00\x00\xa0\xe3\x01\x70\xa0\xe3\x00\x00\x00\xef"
        "hello arm\n";
    return Elf32Program(40, 0x05000000, 0x10000, std::string_view(code, sizeof code - 1));
}

}  // namespace jolt::testing
