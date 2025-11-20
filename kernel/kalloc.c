// kernel/kalloc.c

#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "spinlock.h"
#include "riscv.h"
#include "defs.h"

void freerange(void *pa_start, void *pa_end);

extern char end[]; // first address after kernel.
                   // defined by kernel.ld.

struct run {
  struct run *next;
};

struct {
  struct spinlock lock;
  struct run *freelist;
} kmem;

// [PA4] 전역 변수 정의
struct page pages[PHYSTOP/PGSIZE];   // 물리 페이지 관리 배열
struct page *lru_head = 0;           // LRU 리스트 헤드
struct spinlock lru_lock;            // LRU 리스트 보호 락
int swap_bitmap[SWAPMAX / 32 + 1];   // 스왑 공간 관리 비트맵
// [수정] 락(acquire/release)을 제거했습니다.
void
lru_unlink(struct page *p)
{
  if(p->next == 0 && p->prev == 0) return;

  // acquire(&lru_lock);  <-- 제거함
  
  p->prev->next = p->next;
  p->next->prev = p->prev;

  if(lru_head == p) {
    lru_head = p->next;
    if(lru_head == p)
      lru_head = 0;
  }
  
  p->next = 0;
  p->prev = 0;

  // release(&lru_lock);  <-- 제거함
}

// [수정] 락(acquire/release)을 제거했습니다.
void
lru_link(struct page *p)
{
  // acquire(&lru_lock);  <-- 제거함

  if(lru_head == 0) {
    lru_head = p;
    p->next = p;
    p->prev = p;
  } else {
    struct page *tail = lru_head->prev;
    p->next = lru_head;
    p->prev = tail;
    tail->next = p;
    lru_head->prev = p;
  }
  
  // release(&lru_lock);  <-- 제거함
}

// [수정] kfree는 락이 없어진 lru_unlink를 위해 직접 락을 걸어야 합니다.
void
kfree(void *pa)
{
  struct run *r;

  if(((uint64)pa % PGSIZE) != 0 || (char*)pa < end || (uint64)pa >= PHYSTOP)
    panic("kfree");

  // [수정] 여기서 락을 걸고 해제합니다.
  acquire(&lru_lock);
  lru_unlink(&pages[(uint64)pa / PGSIZE]);
  release(&lru_lock);

  // Fill with junk to catch dangling refs.
  memset(pa, 1, PGSIZE);

  r = (struct run*)pa;

  acquire(&kmem.lock);
  r->next = kmem.freelist;
  kmem.freelist = r;
  release(&kmem.lock);
}

void
kinit()
{
  initlock(&kmem.lock, "kmem");
  
  // [PA4] LRU 락 및 스왑 비트맵 초기화
  initlock(&lru_lock, "lru_lock");
  memset(swap_bitmap, 0, sizeof(swap_bitmap));
  
  freerange(end, (void*)PHYSTOP);
}

void
freerange(void *pa_start, void *pa_end)
{
  char *p;
  p = (char*)PGROUNDUP((uint64)pa_start);
  for(; p + PGSIZE <= (char*)pa_end; p += PGSIZE)
    kfree(p);
}


// [PA4] 외부 함수 선언 (vm.c 등의 함수 사용)
extern void swapwrite(uint64, int);
extern pte_t *walk(pagetable_t, uint64, int);

// Allocate one 4096-byte page of physical memory.
// Returns a pointer that the kernel can use.
// Returns 0 if the memory cannot be allocated.
// [PA4] kalloc function with Page Replacement (Clock Algorithm)
void *
kalloc(void)
{
  struct run *r;

  acquire(&kmem.lock);
  r = kmem.freelist;
  if(r) {
    kmem.freelist = r->next;
    release(&kmem.lock);
  } else {
    release(&kmem.lock); // 메모리가 없으니 락을 풀고 스왑 아웃 시도

    // 1. Victim 선정 (Clock Algorithm)
    struct page *p;
    acquire(&lru_lock);
    
    if(lru_head == 0) {
      release(&lru_lock);
      printf("kalloc: out of memory (no pages)\n");
      return 0;
    }

    while(1) {
      p = lru_head;
      // 해당 페이지의 PTE를 찾음
      // [수정] p->vaddr을 (uint64)로 형변환
      pte_t *pte = walk(p->pagetable, (uint64)p->vaddr, 0);

      // PTE_A (Accessed Bit)가 1이면: 최근 사용됨 -> 기회 제공
      if((*pte) & PTE_A) {
        *pte &= ~PTE_A;   // A 비트 끄기 (0으로 만듦)
        
        // 리스트의 맨 뒤로 보냄 (Second Chance)
        lru_unlink(p);
        lru_link(p);
        
        // 바뀐 헤드(다음 페이지)부터 다시 검사
        continue; 
      } else {
        // PTE_A가 0이면: 오랫동안 사용 안 됨 -> 당첨(Victim)!
        break;
      }
    }

    // 2. 빈 스왑 공간(Swap Slot) 찾기
    int swap_idx = -1;
    // SWAPMAX는 블록 단위이므로, 페이지 단위로 나누어 계산
    int max_swap_pages = SWAPMAX / (PGSIZE / 1024); 

    for(int i = 0; i < max_swap_pages; i++) {
      int word_idx = i / 32;
      int bit_idx = i % 32;
      // 비트가 0인 곳(빈 곳)을 찾음
      if(!((swap_bitmap[word_idx] >> bit_idx) & 1)) {
        swap_idx = i;
        swap_bitmap[word_idx] |= (1 << bit_idx); // 사용 중으로 표시
        break;
      }
    }

    if(swap_idx == -1) {
      release(&lru_lock);
      printf("kalloc: swap space full\n");
      return 0;
    }

    // 3. Swap Out 실행
    // Victim 페이지의 물리 주소 계산
    uint64 pa = (p - pages) * PGSIZE;
    
    
// [수정] 스켈레톤 함수가 내부에서 주소를 계산하므로, 인덱스만 넘겨야 함
    release(&lru_lock); 
    swapwrite(pa, swap_idx); // blkno 계산 삭제하고 swap_idx 직접 사용
    acquire(&lru_lock);

    // 4. PTE 업데이트 (Valid 끄고, Swap 위치 기록)
    // [수정] p->vaddr을 (uint64)로 형변환
    pte_t *pte = walk(p->pagetable, (uint64)p->vaddr, 0);
    
    // PPN 자리에 스왑 인덱스 저장 (Valid bit는 0이 됨)
    *pte = (swap_idx << 10) | PTE_FLAGS(*pte);
    *pte &= ~PTE_V; // 메모리에 없음 표시
    *pte &= ~PTE_A; // A 비트 클리어

    sfence_vma(); // TLB 플러시 (주소 변환 캐시 초기화)

    // LRU 리스트에서 제거 (이제 메모리에 없으므로)
    lru_unlink(p);
    
    release(&lru_lock);

    // 쫓아낸 물리 페이지(pa)를 재사용하기 위해 r에 할당
    r = (struct run*)pa;
  }

  if(r)
    memset((char*)r, 5, PGSIZE); // fill with junk
  return (void*)r;
}