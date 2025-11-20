#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "defs.h"

struct spinlock tickslock;
uint ticks;

extern char trampoline[], uservec[], userret[];

// in kernelvec.S, calls kerneltrap().
void kernelvec();

extern int devintr();

// [PA4] 외부 함수 및 변수 선언 (Swap-In 용)
extern struct page pages[];
extern int swap_bitmap[];
extern void swapread(uint64, int);
extern void lru_link(struct page*);

void
trapinit(void)
{
  initlock(&tickslock, "time");
}

// set up to take exceptions and traps while in the kernel.
void
trapinithart(void)
{
  w_stvec((uint64)kernelvec);
}

//
// handle an interrupt, exception, or system call from user space.
// called from trampoline.S
//
void
usertrap(void)
{
  int which_dev = 0;

  if((r_sstatus() & SSTATUS_SPP) != 0)
    panic("usertrap: not from user mode");

  // send interrupts and exceptions to kerneltrap(),
  // since we're now in the kernel.
  w_stvec((uint64)kernelvec);

  struct proc *p = myproc();
  
  // save user program counter.
  p->trapframe->epc = r_sepc();
  
  uint64 scause = r_scause();

  if(scause == 8){
    // system call

    if(killed(p))
      exit(-1);

    // sepc points to the ecall instruction,
    // but we want to return to the next instruction.
    p->trapframe->epc += 4;

    // an interrupt will change sepc, scause, and sstatus,
    // so enable only now that we're done with those registers.
    intr_on();

    syscall();
  } else if((which_dev = devintr()) != 0){
    // ok
  } 
  // [PA4] Page Fault 처리 (Swap-In)
  // scause 13: Load Page Fault (읽기 시도)
  // scause 15: Store Page Fault (쓰기 시도)
  else if(scause == 13 || scause == 15) {
    uint64 va = PGROUNDDOWN(r_stval()); // 문제가 발생한 가상 주소
    pte_t *pte;
    
    // 유효한 주소인지 확인 (MAXVA 넘으면 안 됨)
    if(va >= MAXVA || (pte = walk(p->pagetable, va, 0)) == 0) {
      setkilled(p); // 진짜 잘못된 접근이면 죽임
    } else {
      // PTE가 유효하지 않은데(PTE_V==0), 내용물이 있으면 -> 스왑된 페이지임!
      if((*pte & PTE_V) == 0 && (*pte & ~0x3FF)) {
        // 1. 새 물리 페이지 할당
        char *mem = kalloc();
        if(mem == 0) {
          // 메모리가 진짜 없으면 프로세스 죽임
          setkilled(p);
        } else {
// 2. 스왑 공간 위치 파악
          int swap_idx = (*pte) >> 10;
          
          // 3. 디스크에서 읽어오기 (Swap-In)
          // [수정] 복잡한 계산 없이 swap_idx 그대로 전달
          swapread((uint64)mem, swap_idx);

         // 4. 스왑 비트맵 해제 (락 추가!)
          extern struct spinlock lru_lock; // 락 가져오기
          acquire(&lru_lock);              // 잠그기
          int word_idx = swap_idx / 32;
          int bit_idx = swap_idx % 32;
          swap_bitmap[word_idx] &= ~(1 << bit_idx);
          release(&lru_lock);              // 풀기

          // 5. PTE 업데이트 (Valid 켜기, 새 물리주소 매핑)
          uint64 pa = (uint64)mem;
          *pte = PA2PTE(pa) | PTE_FLAGS(*pte) | PTE_V;
          *pte &= ~PTE_A; // 갓 불러왔으니 Accessed 비트는 0으로

          // 6. LRU 리스트에 추가 & 페이지 정보 설정
          struct page *pg = &pages[pa / PGSIZE];
          pg->pagetable = p->pagetable;
          // pg->vaddr = (char*)va;
          // lru_link(pg);
          
          // // TLB 플러시
          // sfence_vma();
          // [수정 후] 락을 걸고 호출!
          pg->vaddr = (char*)va;
          
          acquire(&lru_lock); // 락 잠그기
          lru_link(pg);
          release(&lru_lock); // 락 풀기
          
          sfence_vma();
        }
      } else {
        // 스왑된 페이지도 아니면 진짜 Segfault
        printf("usertrap(): unexpected scause 0x%lx pid=%d\n", r_scause(), p->pid);
        printf("            sepc=0x%lx stval=0x%lx\n", r_sepc(), r_stval());
        setkilled(p);
      }
    }
  }
  else {
    printf("usertrap(): unexpected scause 0x%lx pid=%d\n", r_scause(), p->pid);
    printf("            sepc=0x%lx stval=0x%lx\n", r_sepc(), r_stval());
    setkilled(p);
  }

  if(killed(p))
    exit(-1);

  // give up the CPU if this is a timer interrupt.
  if(which_dev == 2)
    yield();

  usertrapret();
}

//
// return to user space
//
void
usertrapret(void)
{
  struct proc *p = myproc();

  // we're about to switch the destination of traps from
  // kerneltrap() to usertrap(), so turn off interrupts until
  // we're back in user space, where usertrap() is correct.
  intr_off();

  // send syscalls, interrupts, and exceptions to uservec in trampoline.S
  uint64 trampoline_uservec = TRAMPOLINE + (uservec - trampoline);
  w_stvec(trampoline_uservec);

  // set up trapframe values that uservec will need when
  // the process next traps into the kernel.
  p->trapframe->kernel_satp = r_satp();         // kernel page table
  p->trapframe->kernel_sp = p->kstack + PGSIZE; // process's kernel stack
  p->trapframe->kernel_trap = (uint64)usertrap;
  p->trapframe->kernel_hartid = r_tp();         // hartid for cpuid()

  // set up the registers that trampoline.S's sret will use
  // to get to user space.
  
  // set S Previous Privilege mode to User.
  unsigned long x = r_sstatus();
  x &= ~SSTATUS_SPP; // clear SPP to 0 for user mode
  x |= SSTATUS_SPIE; // enable interrupts in user mode
  w_sstatus(x);

  // set S Exception Program Counter to the saved user pc.
  w_sepc(p->trapframe->epc);

  // tell trampoline.S the user page table to switch to.
  uint64 satp = MAKE_SATP(p->pagetable);

  // jump to userret in trampoline.S at the top of memory, which 
  // switches to the user page table, restores user registers,
  // and switches to user mode with sret.
  uint64 trampoline_userret = TRAMPOLINE + (userret - trampoline);
  ((void (*)(uint64))trampoline_userret)(satp);
}

// interrupts and exceptions from kernel code go here via kernelvec,
// on whatever the current kernel stack is.
void 
kerneltrap()
{
  int which_dev = 0;
  uint64 sepc = r_sepc();
  uint64 sstatus = r_sstatus();
  uint64 scause = r_scause();
  
  if((sstatus & SSTATUS_SPP) == 0)
    panic("kerneltrap: not from supervisor mode");
  if(intr_get() != 0)
    panic("kerneltrap: interrupts enabled");

  if((which_dev = devintr()) == 0){
    // interrupt or trap from an unknown source
    printf("scause=0x%lx sepc=0x%lx stval=0x%lx\n", scause, r_sepc(), r_stval());
    panic("kerneltrap");
  }

  // give up the CPU if this is a timer interrupt.
  if(which_dev == 2 && myproc() != 0)
    yield();

  // the yield() may have caused some traps to occur,
  // so restore trap registers for use by kernelvec.S's sepc instruction.
  w_sepc(sepc);
  w_sstatus(sstatus);
}

void
clockintr()
{
  if(cpuid() == 0){
    acquire(&tickslock);
    ticks++;
    wakeup(&ticks);
    release(&tickslock);
  }

  // ask for the next timer interrupt. this also clears
  // the interrupt request. 1000000 is about a tenth
  // of a second.
  w_stimecmp(r_time() + 1000000);
}

// check if it's an external interrupt or software interrupt,
// and handle it.
// returns 2 if timer interrupt,
// 1 if other device,
// 0 if not recognized.
int
devintr()
{
  uint64 scause = r_scause();

  if(scause == 0x8000000000000009L){
    // this is a supervisor external interrupt, via PLIC.

    // irq indicates which device interrupted.
    int irq = plic_claim();

    if(irq == UART0_IRQ){
      uartintr();
    } else if(irq == VIRTIO0_IRQ){
      virtio_disk_intr();
    } else if(irq){
      printf("unexpected interrupt irq=%d\n", irq);
    }

    // the PLIC allows each device to raise at most one
    // interrupt at a time; tell the PLIC the device is
    // now allowed to interrupt again.
    if(irq)
      plic_complete(irq);

    return 1;
  } else if(scause == 0x8000000000000005L){
    // timer interrupt.
    clockintr();
    return 2;
  } else {
    return 0;
  }
}