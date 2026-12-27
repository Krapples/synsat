/* cf_memory_info.h - process/system memory queries, transliterated
 * from cdcl/memory_info.{hpp,cpp}. Semantics are identical: 0 means
 * unknown. Used by the cube/competitive memory budgets. */
#ifndef CFULL_CF_MEMORY_INFO_H
#define CFULL_CF_MEMORY_INFO_H

#include <stdint.h>

/* Memory this process holds: private committed bytes on Windows, resident
 * bytes on Linux. 0 if unknown. */
uint64_t cf_process_memory_bytes(void);

/* Physical memory the system can still hand out without paging (Windows
 * available physical memory, Linux MemAvailable). 0 if unknown. */
uint64_t cf_available_memory_bytes(void);

#endif /* CFULL_CF_MEMORY_INFO_H */
