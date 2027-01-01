#ifndef __IDT_H__
#define __IDT_H__
#define IDT_SIZE 256
#include "kernel/kernel.h"
#include "util/memory.h"
#include "util/size.h"
#include "util/new.h"
void load_idt();
void set_idt_gate(int n, uint16_t selector, uint8_t flags);
typedef struct __context_t {
    uint64_t gs, fs, es, ds;
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rbp, rdi, rsi, rdx, rcx, rbx, rax;
    uint64_t vec, errno;
    uint64_t rip, cs, rflags, rsp, ss;
} context_t;
class Context : public NewObject<pml4_addr(PML4::PROCESS_CONTEXT_HEAP), 1024, nullptr, nullptr>, public context_t {
public:
    uint64_t args[(512 - 24 - sizeof(context_t)) / 8];
    uint8_t sse[512];
    Context() {
        memset((context_t*)this, 0, sizeof(context_t));
        memset(args, 0, sizeof(args));
    }
    Context(const context_t& src) {
        *(context_t*)this = src;
        memset(args, 0, sizeof(args));
    }
    Context(const Context& src) {
        *this = src;
    }
    void save_sse() {
        __asm__ __volatile__(
            "fxsave [%[buf]]"
            :
        : [buf] "r"(sse)
            : "memory");
    }
    void load_sse() {
        __asm__ __volatile__(
            "fxrstor [%[buf]]\n\t"
            ::[buf] "r"(sse) : "memory"
        );
    }
};
#endif // __IDT_H__