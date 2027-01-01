#include "kernel/process.h"
#include "util/memory.h"
#include "util/util.h"
#include "debug/log.h"
#include "arch/lapic.h"
#include "kernel/stack.h"
#ifdef TEST_MODE
uint64_t forkdbg[8] = {0,};
uint64_t cowlog[16] = {0,};
#endif
#define PHYS_TO_HHDM(pa) ((void *)((uint64_t)(pa) + HHDM_BASE))
// todo - GPT를 코어마다 따로 둘 수 있도록 나중에 페이지기반으로 코어개수만큼 생성해줘야함
alignas(16) static uint8_t gdt[128];
static GDTR gdtr;
static TSS64 tss;
__attribute__((noinline, optimize("O0")))
static uint64_t make_tss_desc0(uint64_t base, uint32_t limit) {
    return (limit & 0xFFFFULL)
        | ((base & 0xFFFFFFFFULL) << 16)
        | (0x89ULL << 40)
        | ((uint64_t)((limit >> 16) & 0xF) << 48)
        | (((base >> 24) & 0xFFULL) << 56);
}
__attribute__((optimize("O0"), noinline))
void init_tss(uint64_t kernel_stack_phys, uint64_t ist1_phys) {
    memset(gdt, 0, sizeof(gdt));

    auto set_desc = [](uint8_t* dst, uint32_t base, uint32_t limit, uint8_t access, uint8_t flags) {
        dst[0] = limit & 0xFF;
        dst[1] = (limit >> 8) & 0xFF;
        dst[2] = base & 0xFF;
        dst[3] = (base >> 8) & 0xFF;
        dst[4] = (base >> 16) & 0xFF;
        dst[5] = access;
        dst[6] = ((limit >> 16) & 0x0F) | (flags & 0xF0);
        dst[7] = (base >> 24) & 0xFF;
    };

    // Kernel Code/Data/User Code/Data
    set_desc(&gdt[8 * 1], 0, 0, 0x9A, 0x20); // Kernel code
    set_desc(&gdt[8 * 2], 0, 0, 0x92, 0x00); // Kernel data
    set_desc(&gdt[8 * 3], 0, 0, 0xFA, 0x20); // User code
    set_desc(&gdt[8 * 4], 0, 0, 0xF2, 0x00); // User data

    memset(&tss, 0, sizeof(tss));
    tss.rsp0 = kernel_stack_phys;
    tss.ist1 = ist1_phys;
    tss.iomap_base = 0xFFFF;

    uint64_t base = (uint64_t)&tss;
    uint32_t limit = sizeof(TSS64) - 1;
    uart_print(base);
    uart_print("\n");
    volatile uint64_t desc[2]{0, 0};
    asm volatile ("" ::: "memory");
    desc[0] = make_tss_desc0(base, limit);
    asm volatile ("" ::: "memory");
    uart_print_hex(desc[0]);
    uart_print("\n");
    desc[1] = ((base >> 32) & 0xFFFFFFFFULL);
    uart_print(desc[1]);
    asm volatile("" : : "m"(desc[0]), "m"(desc[1]) : "memory");
    uart_print("\n");
    memset(((uint8_t*)&desc[1]) + 4, 0, 4); // 상위 32비트 0으로 초기화
    memcpy(&gdt[8 * 5], (void*)desc, 16);

    char* ch = (char*)desc;
    uart_print_hex(desc[0]);
    uart_print("\n");
    for (int i = 0; i < 16; i++) {
        uart_print_hex2(*ch);
        ch++;
    }
    gdtr.base = (uint64_t)&gdt;
    gdtr.limit = sizeof(gdt) - 1;

    __asm__ __volatile__(
        "lgdt %0\n\t"
        "mov ax, 0x10\n\t"
        "mov ds, ax\n\t"
        "mov es, ax\n\t"
        "mov ss, ax\n\t"
        "mov fs, ax\n\t"
        "mov gs, ax\n\t"
        "push 0x08\n\t"
        "lea rax, [rip + 1f]\n\t"
        "push rax\n\t"
        "retfq\n\t"
        "1:\n\t"
        : : "m"(gdtr));
    uint16_t tss_sel = 0x28;
    asm volatile("ltr %0" : : "m"(tss_sel));
}
__attribute__((noinline))
void* mmap_entry::operator new(size_t size) noexcept {
    mmap_entry* new_entry = (mmap_entry*)MMAP_ENTRY_BASE;
    while (new_entry->flags & MMAP_USED) {
        new_entry++;
    }
    new_entry->flags = MMAP_USED;
	return new_entry;
}
void mmap_entry::operator delete(void* ptr) {
    if (ptr == nullptr) return;
    mmap_entry* entry = (mmap_entry*)ptr;
    entry->flags = 0; // 사용 중이 아님으로 표시
}
queue<size_t>* process_queue;
alignas(queue<size_t>) uint8_t process_queue_buf[sizeof(queue<size_t>)];

HeapTree<KEvent>* time_event;
alignas(HeapTree<KEvent>) uint8_t time_event_buf[sizeof(HeapTree<KEvent>)];

vector<KEvent>* xhci_event;
alignas(vector<KEvent>) uint8_t xhci_event_buf[sizeof(vector<KEvent>)];

Process* now_process = 0;
alignas(64) uint8_t sse_template[512];

void pinit(void* obj) {
	Process* process = (Process*)obj;
    // 한 번만
    process->pallocator = new (process->allocator_buffer) VirtPageAllocator();
    process->cr3 = phy_page_allocator->alloc_phy_page() + HHDM_BASE;
    process->mmap_table = nullptr;
	process->kernel_stack = (uint64_t*)new Kernel_Stack;

    uint64_t lcr3 = virt_page_allocator->getCr3() + HHDM_BASE;
    memset((void*)(process->cr3), 0, PageSize / 2);                              // 하위 절반 초기화
    memcpy((void*)(process->cr3 + 256ull * 8), (void*)(lcr3 + 256ull * 8), 256ull * 8); // 커널 공간 복사
    process->pallocator->init(phy_page_allocator, process->cr3);
    process->sse_buffer = new SSEBuffer();
	memcpy(process->sse_buffer->addr(), sse_template, 512);
}
Process::Process(uint64_t cs, uint64_t ss, Partition* partition,
    uint64_t cwd_cluster, bool full_init) {

    code_va_base = 0x400000;
    time_slice = 100;
    user_stack_bottom = 0x00007FFFFFF000;
    user_stack_top = user_stack_bottom - PageSize * 4;
    console_pid = -1;
    *(--kernel_stack) = ss;
    *(--kernel_stack) = user_stack_bottom;
    *(--kernel_stack) = 0x202;
    *(--kernel_stack) = cs;
    *(--kernel_stack) = (uint64_t)code_va_base;
    for (int i = 0; i < 2; i++) *(--kernel_stack) = 0;
    for (int i = 0; i < 15; i++) *(--kernel_stack) = 0;
    for (int i = 0; i < 4; i++) *(--kernel_stack) = ss;

    current_partition = partition;
    this->cwd_cluster = cwd_cluster;
    state = 1;
    parent = -1ull;
    if (full_init) {
        open_files.push_back(new STDIn());
        open_files.push_back(new STDOut());
        open_files.push_back(new STDOut());
    }
    signal_save_queue = nullptr;
}
Process::~Process() {
    for (size_t i = 0; i < open_files.get_size(); i++) {
		File* f = (File*)open_files[i];
		if (f) f->close();
    }
    while (signal_save_queue) {
        auto next = (Context*)signal_save_queue->args[0];
        delete signal_save_queue;
        signal_save_queue = next;
    }
    pallocator->free_all_low_pages(); // 하위 날리면 cr3 하위도 깨끗해짐

    mmap_entry* entry = mmap_table;
    while (entry) {
        mmap_entry* next = entry->next;
        delete entry;
        entry = next;
    }
    mmap_table = nullptr;

    kernel_stack = (uint64_t*)Kernel_Stack::get_stack_top((uint64_t)kernel_stack);

    for (uint64_t i = 0; i < children.size(); i++) {
        Process* child = GetProcess(children[i]);
        if (child->parent == id) {
            child->parent = (uint64_t)-1;
            if (child->state & PROCESS_STATE_ZOMBIE)
                operator delete(child);
        }
    }

    memcpy(sse_buffer->addr(), sse_template, 512);
    state |= PROCESS_STATE_ZOMBIE;
	Process* parent_process = GetProcess(parent);
    if(parent_process->state & PROCESS_STATE_CHILD_WAIT) {
        parent_process->state &= ~PROCESS_STATE_CHILD_WAIT;
        parent_process->state &= ~PROCESS_STATE_WAITING;
		((context_t*)parent_process->kernel_stack)->rax = id; // wait에서 반환값으로 자식 PID 전달
		add_process(parent_process->id);
    }
}
void Process::save_sse() {
    if (!this) return;
	__asm__ __volatile__(
        "fxsave [%[buf]]"
        :
		: [buf] "r"(sse_buffer->addr())
        : "memory");
}
void pdestroy(void* obj) {
    Process* process = (Process*)obj;
    phy_page_allocator->put_page(process->cr3 - HHDM_BASE);
	delete (Kernel_Stack*)process->kernel_stack;
    delete process->sse_buffer;
}
void Process::addCode(void* code_addr) {
    uint64_t code = phy_page_allocator->alloc_phy_page();
    memcpy((void*)(code + HHDM_BASE), code_addr, PageSize);
    pallocator->alloc_virt_page(code_va_base, code, VirtPageAllocator::P | VirtPageAllocator::RW | VirtPageAllocator::US);
    code_va_base += PageSize;
}
extern "C" char sig_entry[];
extern "C" char sig_entry_end[];
void Process::init_trampoline() {
    uint8_t* pa = (uint8_t*)phy_page_allocator->alloc_phy_page();
    size_t size = sig_entry_end - sig_entry;
    memcpy(pa + HHDM_BASE, sig_entry, size);
    trampoline_pa = (uint64_t)pa;
}
void Process::set_trampoline() {
    pallocator->alloc_virt_page(code_va_base, trampoline_pa, VirtPageAllocator::P | VirtPageAllocator::US);
    phy_page_allocator->get_page(trampoline_pa);
}
void Process::setHeap() {
    heap_bottom = code_va_base + PageSize;
	heap_top    = heap_bottom;    // 힙은 비어있는 상태로 시작
}
uint64_t sig_page_phys;
alignas(Process) uint8_t idle_process_buf[sizeof(Process)];
Process* idle_process;
__attribute__((naked))
void idle_process_func();
void init_process() {
    process_queue = new (process_queue_buf) queue<size_t>();
	time_event = new (time_event_buf) HeapTree<KEvent>((void*)0xFFFF840000000000);
    xhci_event = new (xhci_event_buf) vector<KEvent>;
    Kernel_Stack::init();
    //virt_page_allocator->free_all_low_pages();
    for (uint64_t i = 256; i <= 268; i++) {
        volatile uint64_t* pml4_entry_addr = (volatile uint64_t*)(0xFFFF000000000000 + (i << 39));
        *pml4_entry_addr = 0;
    }
    idle_process = (Process*)::operator new (sizeof(Process), idle_process_buf);
    idle_process->cr3 = virt_page_allocator->getCr3() + HHDM_BASE;
    idle_process->state = 1;
    idle_process->code_va_base = (uint64_t)idle_process_func;
    idle_process->kernel_stack = (uint64_t*)new Kernel_Stack;
    idle_process->user_stack_bottom = (uint64_t)idle_process->kernel_stack;
    idle_process->user_stack_top = (uint64_t)idle_process->kernel_stack - PageSize;
    idle_process->pallocator = virt_page_allocator; // 재사용
    idle_process->time_slice = 10;
    idle_process->id = IDLE_PROCESS_PID; // idle 프로세스는 고유한 ID가 없음
    *(--idle_process->kernel_stack) = 0x10;
    *(--idle_process->kernel_stack) = idle_process->user_stack_bottom;
    *(--idle_process->kernel_stack) = 0x202; // rflags
    *(--idle_process->kernel_stack) = 0x08;  // cs
    *(--idle_process->kernel_stack) = (uint64_t)idle_process->code_va_base; // rip
    for (int i = 0; i < 2; i++) *(--idle_process->kernel_stack) = 0;
    for (int i = 0; i < 15; i++) {
        *(--idle_process->kernel_stack) = 0;
    }
    for (int i = 0; i < 4; i++) {
        *(--idle_process->kernel_stack) = 0x10;
    }
    sig_page_phys = phy_page_allocator->alloc_phy_page();
    uint32_t mxcsr = 0x1F80;
    __asm__ __volatile__(
        "fninit\n\t"
        "ldmxcsr %[mx]\n\t"
        "fxsave %[buf]\n\t"
        : [buf] "=m"(sse_template)
        : [mx] "m"(mxcsr)
        :
    );
    idle_process->sse_buffer = new SSEBuffer();
    memcpy(idle_process->sse_buffer->addr(), sse_template, 512);
    Process::init_trampoline();
}
void add_process(size_t index) {
	if (index == IDLE_PROCESS_PID) {
        return; // idle은 큐에 넣지 않음
    }
    Process* p = (Process*)Process::get(index);
    if (p) p->state &= ~PROCESS_STATE_WAITING;
    process_queue->enqueue(index);
}
void add_process(size_t index, uint64_t result) {
    if (index == IDLE_PROCESS_PID) {
        return; // idle은 큐에 넣지 않음
    }
    Process* p = (Process*)Process::get(index);
    if (p) p->state &= ~PROCESS_STATE_WAITING;
    ((context_t*)p->kernel_stack)->rax = result;
    process_queue->enqueue(index);
}
Process* GetProcess(size_t index) {
    Process* result = (Process*)Process::get(index);
    return result == nullptr ? idle_process : result;
}
Process* next_process() {
	if (process_queue->isEmpty()) return idle_process;
    uint64_t index = process_queue->dequeue();
    if (index > get_max_process_id()) {
		return next_process(); // 범위 초과된 PID는 건너뛰기
    }
	Process* result = GetProcess(index);
	if (result == nullptr) {
		return next_process(); // 존재하지 않는 프로세스는 건너뛰기
    }
    if ((result->state & 0b1) == 0) {
		return next_process(); // 할당되지 않은 프로세스는 건너뛰기
    }
    if (result->state & PROCESS_STATE_ZOMBIE) return next_process(); // zombie skip
    return result;
}
__attribute__((noreturn))
void Process::run_process() {
    tss.rsp0 = (uint64_t)this->kernel_stack + sizeof(context_t);
    uint64_t now_rsp = (uint64_t)this->kernel_stack;
    __asm__ __volatile__(
		"fxrstor [%[buf]]\n\t"
		::[buf] "r"(sse_buffer->addr()) : "memory"
    );
    virt_page_allocator = this->pallocator;
    virt_page_allocator->setCr3();
    if (((context_t*)now_rsp)->cs & 0b11)
        run_signal((context_t*)now_rsp);
    __asm__ __volatile__ (
        "mov rsp, %[now_rsp]\n\t"
        "pop rax\n\t"
        "mov gs, ax\n\t"
        "pop rax\n\t"
        "mov fs, ax\n\t"
        "pop rax\n\t"
        "mov es, ax\n\t"
        "pop rax\n\t"
        "mov ds, ax\n\t"
        "pop r15\n\t"
        "pop r14\n\t"
        "pop r13\n\t"
        "pop r12\n\t"
        "pop r11\n\t"
        "pop r10\n\t"
        "pop r9\n\t"
        "pop r8\n\t"
        "pop rbp\n\t"
        "pop rdi\n\t"
        "pop rsi\n\t"
        "pop rdx\n\t"
        "pop rcx\n\t"
        "pop rbx\n\t"
        "pop rax\n\t"
        "add rsp, 16\n\t"
        "iretq\n\t"
        :
        : [now_rsp]"a"(now_rsp)
    );
    __builtin_unreachable();
}
__attribute__((noreturn))
void Process::enter_process() {
    tss.rsp0 = (uint64_t)this->kernel_stack + sizeof(context_t);
    uint64_t now_rsp = (uint64_t)this->kernel_stack;
    if (((context_t*)now_rsp)->cs & 0b11)
        run_signal((context_t*)now_rsp);
    __asm__ __volatile__(
        "mov rsp, %[now_rsp]\n\t"
        "pop rax\n\t"
        "mov gs, ax\n\t"
        "pop rax\n\t"
        "mov fs, ax\n\t"
        "pop rax\n\t"
        "mov es, ax\n\t"
        "pop rax\n\t"
        "mov ds, ax\n\t"
        "pop r15\n\t"
        "pop r14\n\t"
        "pop r13\n\t"
        "pop r12\n\t"
        "pop r11\n\t"
        "pop r10\n\t"
        "pop r9\n\t"
        "pop r8\n\t"
        "pop rbp\n\t"
        "pop rdi\n\t"
        "pop rsi\n\t"
        "pop rdx\n\t"
        "pop rcx\n\t"
        "pop rbx\n\t"
        "pop rax\n\t"
        "add rsp, 16\n\t"
        "iretq\n\t"
        :
    : [now_rsp] "a"(now_rsp)
        );
    __builtin_unreachable();
}
mmap_entry* Process::isAddrInMMap(uint64_t va) const {
    mmap_entry* entry = mmap_table;
    while (entry) {
        if (entry->va_start <= va && va <= entry->va_end) {
            return entry;
        }
        entry = entry->next;
    }
    return nullptr;
}
volatile uint32_t mmap_lock = 0;
inline void _lockmmap() {
    while (__atomic_test_and_set(&mmap_lock, __ATOMIC_ACQUIRE)) {
		__asm__ __volatile__ ("pause");
    }
}
inline void _unlockmmap() {
    __atomic_clear(&mmap_lock, __ATOMIC_RELEASE);
}
//__attribute__((optimize("O0")))
uint64_t Process::mmap(uint64_t size, uint64_t flags, uint64_t arg) {
	if (size == 0) return ~0ULL;
	_lockmmap();
    uint64_t page_count = (size + PageSize - 1) / PageSize;
    volatile mmap_entry* entry = mmap_table;
	volatile mmap_entry* last = nullptr;
    while (entry != nullptr) {
        if (last == nullptr) {
            if (user_stack_top - entry->va_end > page_count * PageSize) {
                break;
            }
        }
        else {
            if (last->va_start - entry->va_end > page_count * PageSize) {
                break;
            }
        }
        last = entry;
        entry = entry->next;
    }
    if (entry == nullptr)
        if (last != nullptr)
            if (last->va_start - (page_count * PageSize) < heap_top) {
                _unlockmmap();
                return ~0ULL; // 할당 불가
			}
    volatile mmap_entry* new_entry = new mmap_entry();
    if (last) {
        last->next = (mmap_entry*)new_entry;
		new_entry->next = (mmap_entry*)entry;
        new_entry->va_end = last->va_start - 1;
		new_entry->va_start = last->va_start - page_count * PageSize;
        new_entry->arg = arg;
		new_entry->flags |= flags;
    } else {
        mmap_table = (mmap_entry*)new_entry;
        mmap_table->next = (mmap_entry*)entry;
		mmap_table->va_end = user_stack_top - 1;
		mmap_table->va_start = user_stack_top - page_count * PageSize;
		mmap_table->arg = arg;
		mmap_table->flags |= flags;
    }
	_unlockmmap();
	return new_entry->va_start;
}
bool Process::munmap(uint64_t va, uint64_t size) {
    if (size == 0) return false;
    _lockmmap();
    uint64_t page_count = (size + PageSize - 1) / PageSize;
    mmap_entry* entry = mmap_table;
    mmap_entry* last = nullptr;
    while (entry != nullptr) {
        if (entry->va_start <= va && va <= entry->va_end) {
            break;
        }
        last = entry;
        entry = entry->next;
    }
    if (entry == nullptr || va + page_count * PageSize - 1 > entry->va_end) {
        _unlockmmap();
        return false; // 해당 영역이 mmap된 영역과 일치하지 않음
    }
    //pallocator->free_virt_pages(va, page_count * PageSize);
    if (entry->va_start == va && entry->va_end == va + page_count * PageSize - 1) {
        // 완전히 일치하는 경우, 엔트리를 제거
        if (last) {
            last->next = entry->next;
        } else {
            mmap_table = entry->next;
        }
		delete entry;
    } else if (entry->va_start == va) {
        // 시작 부분이 일치하는 경우, 시작 주소를 조정
        entry->va_start += page_count * PageSize;
    } else if (entry->va_end == va + page_count * PageSize - 1) {
        // 끝 부분이 일치하는 경우, 끝 주소를 조정
        entry->va_end -= page_count * PageSize;
    } else {
        // 중간 부분이 일치하는 경우, 엔트리를 분할
        mmap_entry* new_entry = (mmap_entry*)MMAP_ENTRY_BASE;
        while (new_entry->flags & MMAP_USED) {
            new_entry++;
        }
        new_entry->flags = entry->flags; // 기존 엔트리의 플래그 복사
        new_entry->va_start = va + page_count * PageSize;
        new_entry->va_end = entry->va_end;
        new_entry->arg = entry->arg; // 기존 엔트리의 arg 복사
        new_entry->next = entry->next;
		entry->va_end = va - 1; // 기존 엔트리의 끝
        entry->next = new_entry;
	}
    _unlockmmap();
	return true;
}
void Process::msg_recv(msg_t msg,bool blocking) {
    if (id == -1) {
        return;
    }
    lock_msg();
    if (msg.type == MSG_MOUSE_MOVE) {
        msg_t* last = msgq.peek_back();
        if (last && last->type == MSG_MOUSE_MOVE) {
            last->payload.params.arg[0] = msg.payload.params.arg[0];
            last->payload.params.arg[1] = msg.payload.params.arg[1];
            unlock_msg();
            return;  // enqueue 없이 그냥 업데이트만
        }
    }
    if (msgq.get_size() > ((msg.sender_pid == ((uint64_t)-1)) ? MAX_MESSAGE_QUEUE_INT : MAX_MESSAGE_QUEUE_SIZE)) {
        if (blocking) {
			waiting_msgq.enqueue(msg.sender_pid); // 메시지 보낸 프로세스 PID 대기 큐에 추가
			unlock_msg();
            simple_wait();
            lock_msg();
        }
        else {
			unlock_msg();
			return; // 큐가 가득 찼으면 메시지 버리기
        }
    }
    msgq.enqueue(msg);
    if (state & PROCESS_STATE_MSGWAIT) {
        state &= ~PROCESS_STATE_MSGWAIT; // 메시지 대기 상태 해제
        state &= ~PROCESS_STATE_WAITING; // 대기 상태 해제
        add_process(id); // 프로세스 스케줄링 큐에 추가
    }
    unlock_msg();
}
bool Process::msg_pop(msg_t* msg) {
    while (!waiting_msgq.isEmpty()) {
		uint64_t pid = waiting_msgq.dequeue();
		Process* p = GetProcess(pid);
		if (p != idle_process) {
			p->state &= ~PROCESS_STATE_WAITING; // 대기 상태 해제
			add_process(pid); // 프로세스 스케줄링 큐에 추가
			break;
		}
	}
    if (msgq.isEmpty()) {
        return false;
    }
	*msg = msgq.dequeue();
    return true;
}
bool Process::msg_empty() const {
    return msgq.isEmpty();
}
uint64_t Process::fork(context_t* ctx) {
#ifdef TEST_MODE
    uint64_t __f0 = rdtsc_get();
#endif
    Process* child = new Process(0x1B, 0x23, this->current_partition, this->cwd_cluster, false);
    memcpy(child->kernel_stack, ctx, sizeof(context_t));
    ((context_t*)child->kernel_stack)->rax = 0; // 자식 프로세스에서는 fork의 반환값이 0
	((context_t*)child->kernel_stack)->rip = ctx->rip;
#ifdef TEST_MODE
    uint64_t __f1 = rdtsc_get();
#endif // 실행 위치는 부모와 동일
    if (!child->pallocator->copy(*pallocator, 0x400000, code_va_base + PageSize - 0x400000)) { // 코드 복사
        delete child;
		return ~0ULL; // 복사 실패 시 -1 반환
    }
    child->code_va_base = this->code_va_base;
    child->heap_bottom = this->heap_bottom;
    child->heap_top = this->heap_top;
    child->console_pid = this->console_pid;
	if (!child->pallocator->copy(*pallocator, heap_top, heap_bottom - heap_top)) { // 힙 복사
        delete child;
		return ~0ULL; // 복사 실패 시 -1 반환
    }
    child->user_stack_bottom = this->user_stack_bottom;
	child->user_stack_top = this->user_stack_top;
	if (!child->pallocator->copy(*pallocator, user_stack_top, user_stack_bottom - user_stack_top)) { // 사용자 스택 복사
        delete child;
		return ~0ULL; // 복사 실패 시 -1 반환
    }
	mmap_entry* entry = this->mmap_table;
	mmap_entry* last_child_entry = nullptr;
	while (entry != nullptr) {
        mmap_entry* new_entry = new mmap_entry();
        new_entry->flags = entry->flags;
        new_entry->va_start = entry->va_start;
        new_entry->va_end = entry->va_end;
        new_entry->arg = entry->arg;
		new_entry->next = nullptr;
		if (!(new_entry->flags & MMAP_SHARED)) {
            if (!child->pallocator->copy(*pallocator, entry->va_start, entry->va_end - entry->va_start + 1)) { // mmap된 영역 복사
                delete child;
                return ~0ULL; // 복사 실패 시 -1 반환
            }
        }
        if (last_child_entry) {
            last_child_entry->next = new_entry;
        } else {
            child->mmap_table = new_entry;
        }
        last_child_entry = new_entry;
        entry = entry->next;
    }
    Context* signals = this->signal_save_queue;
    Context* last_signal = nullptr;
    while (signals) {
        Context* new_signal = new Context(*signals);
        if (last_signal) {
            last_signal->args[0] = (uint64_t)new_signal;
        }
        else {
            child->signal_save_queue = new_signal;
        }
        last_signal = new_signal;
        signals = (Context*)signals->args[0];
    }
    memcpy(child->signal_handlers, signal_handlers, sizeof(signal_handlers));
	#ifdef TEST_MODE
    uint64_t __f2 = rdtsc_get();
#endif
	for (size_t i = 0; i < open_files.get_size(); i++) {
        File* f = (File*)open_files[i];
        f->open();
		child->open_files.push_back(f); // 열린 파일 포인터 공유 (참조 카운트 증가)
    }
	child->parent = this->id;
    this->children.push_back(child->id);
	process_queue->enqueue(child->id);
#ifdef TEST_MODE
    uint64_t __f3 = rdtsc_get();
    forkdbg[0] = __f1 - __f0;
    forkdbg[1] = __f2 - __f1;
    forkdbg[2] = __f3 - __f2;
#endif
	return child->id;
}
uint64_t Process::exec(const char* path, const char* argv[], context_t* ctx) {
    File* file = vfs_open(path, current_partition, cwd_cluster);
    if (file == nullptr) {
        return ~0ULL; // 파일 열기 실패 시 -1 반환
    }
    // 1. 유저 공간 날리기
    int argc = 0;
    uint64_t tmp_pa = 0;
    if (argv != nullptr) {
        while (argv[argc] != nullptr) argc++;
    }
    if (argc > 0) {
        tmp_pa = phy_page_allocator->alloc_phy_page();
        uint8_t* buf = (uint8_t*)(tmp_pa + HHDM_BASE);
        uint64_t* off_arr = (uint64_t*)buf;
        uint64_t data_off = (uint64_t)argc * 8;
        for (int i = 0; i < argc; i++) {
            off_arr[i] = data_off;
            uint64_t len = strlen(argv[i]) + 1;
            memcpy(buf + data_off, argv[i], len);
            data_off += len;
        }
    }
    pallocator->free_all_low_pages();

    // 2. 새 바이너리 로딩
    code_va_base = 0x400000;
    time_slice = 100;
    user_stack_bottom = 0x00007FFFFFF000;
    user_stack_top = user_stack_bottom - PageSize * 4;

    state = 1;
    uint64_t readbuffer = phy_page_allocator->alloc_phy_page() + HHDM_BASE;
    while (file->read((void*)readbuffer, PageSize) > 0) {
        addCode((void*)readbuffer);
    }
    phy_page_allocator->put_page(readbuffer - HHDM_BASE);
    delete file;
    set_trampoline();
    // 3. 힙 리셋
    setHeap();

    // 4. open_files 정리 (stdin/stdout/stderr 유지)
	while (open_files.get_size() > 3) {
		size_t last = open_files.get_size() - 1;
		File* f = (File*)open_files[last];
		if (f) f->close();
		open_files.erase(last);
	}

    // 5. 커널 스택 프레임 리셋
    memset((void*)ctx, 0, sizeof(context_t));
	ctx->rip = 0x400000; // 새 코드의 시작 주소
	ctx->rsp = user_stack_top; // 새 사용자 스택의 시작 주소
	ctx->rdi = 0;
	ctx->rsi = 0;
	if (argc > 0 && tmp_pa) {
		uint64_t stack_page_va = user_stack_bottom - PageSize;
		uint64_t stack_page_pa = phy_page_allocator->alloc_phy_page();
		pallocator->alloc_virt_page(stack_page_va, stack_page_pa,
			VirtPageAllocator::P | VirtPageAllocator::RW | VirtPageAllocator::US);
		uint8_t* tmp = (uint8_t*)(tmp_pa + HHDM_BASE);
		uint64_t* off_arr = (uint64_t*)tmp;
		uint8_t* page_buf = (uint8_t*)(stack_page_pa + HHDM_BASE);
		int64_t cursor = PageSize;
		uint64_t str_user_addrs[64];
		int safe_argc = argc > 64 ? 64 : argc;
		for (int i = safe_argc - 1; i >= 0; i--) {
			const char* s = (const char*)(tmp + off_arr[i]);
			int len = strlen(s) + 1;
			cursor -= len;
			memcpy(page_buf + cursor, s, len);
			str_user_addrs[i] = stack_page_va + cursor;
		}
		cursor &= ~15LL;
		cursor -= 8;
		*(uint64_t*)(page_buf + cursor) = 0ULL;
		for (int i = safe_argc - 1; i >= 0; i--) {
			cursor -= 8;
			*(uint64_t*)(page_buf + cursor) = str_user_addrs[i];
		}
		uint64_t argv_user = stack_page_va + cursor;
		cursor -= 8;
		*(uint64_t*)(page_buf + cursor) = (uint64_t)safe_argc;
        ctx->rsp = (stack_page_va + cursor) & ~0xFULL;   // 16 내림 정렬
		ctx->rdi = (uint64_t)safe_argc;
		ctx->rsi = argv_user;
		phy_page_allocator->put_page(tmp_pa);
	}
    memset(signal_handlers, 0, sizeof(signal_handlers));
	ctx->rflags = 0x202; // 인터럽트 허용
    ctx->cs = 0x1B; // 사용자 코드 세그먼트
	ctx->ss = 0x23; // 사용자 데이터 세그먼트
    ctx->fs = ctx->ss;
	ctx->gs = ctx->ss;
	ctx->ds = ctx->ss;
	ctx->es = ctx->ss;
	return 0; // exec 성공 시 0 반환
}
uint64_t Process::wait() {
	for (uint64_t i = 0; i < children.size(); i++) {
		Process* child = GetProcess(children[i]);
		if (child->state & PROCESS_STATE_ZOMBIE) {
			uint64_t result = child->time_slice; // 임시로 time_slice에 종료 코드를 저장
			operator delete(child);
			children.erase(i);
			return result;
		}
	}
    Process* child = GetProcess(child_zombie_wait());
    if (child) {
        uint64_t result = child->time_slice;
		uint64_t child_id = child->id;
        operator delete(child);
        for(uint64_t i = 0; i < children.size(); i++) {
            if (children[i] == child_id) {
                children.erase(i);
                break;
            }
        }
        return result;
    }
    return ~0ULL; // 오류 시 -1 반환
}
#define min(a, b) ((a) < (b) ? (a) : (b))
extern uint64_t next_process_time;
void Process::kill(uint64_t result) {
    Process* exiting = this;
    exiting->time_slice = result;
    exiting->~Process();
    if (exiting->parent == (uint64_t)-1) {
        Process::operator delete(exiting);
    }
    if (now_process == exiting) {
        now_process = next_process();
        next_process_time = tsc_get() + ms_to_ticks(now_process->time_slice);
        uint64_t nexttime = next_process_time;
        if (time_event->isEmpty() == false) {
            nexttime = min(next_process_time, time_event->top().time);
        }
        tsc_deadline_set(nexttime);
        now_process->run_process();
    }
}
uint64_t Process::run_signal(context_t* ctx, int signo) {
    if (signo >= SIGCOUNT || signo <= 0) return -1;
    
    if (signo == SIGKILL) {
        kill((uint64_t)signo << 32);
        return 0;
    }
    if (signal_handlers[signo] == SIG_IGN) {
        return 0;
    }
    else if (signal_handlers[signo] == SIG_DFL) {
        if (SIGRTMIN <= signo && signo <= SIGRTMAX) {
            kill((uint64_t)signo << 32);
        }
        switch (signo) {
        case SIGHUP:
        case SIGINT:
        case SIGQUIT:
        case SIGILL:
        case SIGTRAP:
        case SIGABRT:
        case SIGBUS:
        case SIGFPE:
        case SIGUSR1:
        case SIGSEGV:
        case SIGUSR2:
        case SIGPIPE:
        case SIGALRM:
        case SIGTERM:
        case SIGXCPU:
        case SIGXFSZ:
        case SIGVTALRM:
        case SIGPROF:
        case SIGPOLL:
        case SIGSYS:
            kill((uint64_t)signo << 32);
            return 0;
        }
        return 0;
    }
    else {
        if (signo >= sizeof(signal_handlers) / sizeof(*signal_handlers)) return -1;
        Context* new_context = new Context(*ctx);
        new_context->args[0] = (uint64_t)signal_save_queue;
        signal_save_queue = new_context;
        signal_save_queue->save_sse();
        ctx->rsp -= 128;
        ctx->rsp &= ~15LL;
        ctx->rip = code_va_base;
        ctx->rdi = signo;
        ctx->rsi = signal_handlers[signo];
        return 0;
    }
}
uint64_t Process::signal(size_t signo) {
    if (signo < SIGCOUNT) {
        signals_pending |= 1ull << signo;
        return 0;
    }
    return 22;
}
uint64_t Process::run_signal(context_t* ctx) {
    while (signals_pending) {
        size_t i = __builtin_ctzll(signals_pending);
        signals_pending &= ~(1ull << i);
        run_signal(ctx, i);
    }
    return 0;
}
uint64_t Process::exit_signal(context_t* ctx) {
    if (signal_save_queue == nullptr) {
        kill((uint64_t)SIGSEGV << 32);
    }
    *ctx = *signal_save_queue;
    signal_save_queue->load_sse();
    uint64_t save = signal_save_queue->args[0];
    delete signal_save_queue;
    signal_save_queue = (Context*)save;
    return 0;
}
uint64_t get_process_count() {
    return Process::get_count();
}
uint64_t get_max_process_id() {
    return Process::max();
}
__attribute__((naked))
void idle_process_func() {   // 최대한 메모리를 안먹기 위해 
    __asm__ __volatile__(
        "1:\n\t"
        "hlt\n\t"
        "jmp 1b\n\t"
    );
}