#include "kernel/types.h"
#include "kernel/stat.h"
#include "user/user.h"
#include "kernel/fcntl.h"

#define N_PAGES 35000 // <-- 140MB (128MB 메모리보다 큼 -> 스왑 폭발!)

// [수정] 배열을 main 함수 밖으로 뺐습니다! (이제 스택이 터지지 않습니다)
char *addrs[N_PAGES]; 

void
main(int argc, char *argv[])
{
  int i;
  int read_count = 0, write_count = 0;
  
  printf("Swap Test (32MB Memory) Starting...\n");

  swapstat(&read_count, &write_count);
  printf("Initial stats - Read: %d, Write: %d\n", read_count, write_count);
  
  // 1. 대량 메모리 할당 (스왑 아웃 유도)
  printf("Allocating %d pages...\n", N_PAGES);
  for(i = 0; i < N_PAGES; i++){
    addrs[i] = sbrk(4096); 
    if(addrs[i] == (char*)-1){
      printf("sbrk failed at iteration %d (Memory Full)\n", i);
      // 메모리가 꽉 찼으면 여기서 멈춤
      break;
    }
    
    // 데이터 기록
    addrs[i][0] = (i % 128); 
    
    if(i % 1000 == 0) printf("Allocated %d pages...\n", i);
  }
  
  int allocated_pages = i;
  printf("Allocation Done (%d pages). Checking stats...\n", allocated_pages);
  swapstat(&read_count, &write_count);
  printf("After Alloc - Read: %d, Write: %d\n", read_count, write_count);

  // 2. 데이터 검증 (스왑 인 유도)
  printf("Verifying Data...\n");
  for(i = 0; i < allocated_pages; i++){
    char val = addrs[i][0];
    if(val != (char)(i % 128)){
      printf("Error: Page %d corrupted! Expected %d, got %d\n", i, (i%128), val);
      exit(1);
    }
  }

  printf("Verification Passed! Swap works correctly.\n");
  
  swapstat(&read_count, &write_count);
  printf("Final stats - Read: %d, Write: %d\n", read_count, write_count);
  
  exit(0);
}