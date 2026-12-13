#include "crash_diagnostics.h"
#include "esp_core_dump.h"
#include "esp_heap_caps.h"
#include "esp_attr.h"
#include <stdio.h>
#include <string.h>

typedef struct { uint32_t magic, bytes, caps, check; } allocation_failure_t;
static RTC_NOINIT_ATTR volatile allocation_failure_t s_failure;
static allocation_failure_t s_previous_failure;
static esp_core_dump_summary_t s_summary;
static bool s_present;
static esp_err_t s_image_error=ESP_ERR_NOT_FOUND;
static char s_reason[192];

/* Heap failure callbacks must never allocate, log or take application locks. */
static void IRAM_ATTR allocation_failed(size_t bytes, uint32_t caps, const char *function)
{
    (void)function;
    s_failure.check=0;
    s_failure.magic=0x414c4c33; s_failure.bytes=(uint32_t)bytes; s_failure.caps=caps;
    s_failure.check=0x414c4c33^(uint32_t)bytes^caps;
}

static allocation_failure_t read_failure(void)
{
    allocation_failure_t value={s_failure.magic,s_failure.bytes,s_failure.caps,s_failure.check};
    if (value.magic!=0x414c4c33 || value.check!=(value.magic^value.bytes^value.caps)) return (allocation_failure_t){0};
    return value;
}

void crash_diagnostics_init(void)
{
    s_present=false; memset(&s_summary,0,sizeof(s_summary)); s_reason[0]=0;
    s_previous_failure=read_failure();
    s_failure.magic=s_failure.check=0;
    heap_caps_register_failed_alloc_callback(allocation_failed);
    /* Read/map once on app_main's internal stack, before normal services start.
       HTTP polling only copies this summary; no flash write or heap dump API. */
    s_image_error=esp_core_dump_image_check();
    if (s_image_error==ESP_OK) {
        s_image_error=esp_core_dump_get_summary(&s_summary);
        s_present=s_image_error==ESP_OK;
        if (s_present) {
            s_summary.exc_task[sizeof(s_summary.exc_task)-1]=0;
            s_summary.app_elf_sha256[sizeof(s_summary.app_elf_sha256)-1]=0;
            esp_core_dump_get_panic_reason(s_reason,sizeof(s_reason));
        }
    }
}

static void add_hex(cJSON *object,const char *name,uint32_t value)
{
    char text[12]; snprintf(text,sizeof(text),"0x%08lx",(unsigned long)value);
    cJSON_AddStringToObject(object,name,text);
}

void crash_diagnostics_add_state(cJSON *root)
{
    cJSON *crash=cJSON_AddObjectToObject(root,"crash_diagnostics");
    cJSON_AddBoolToObject(crash,"present",s_present);
    cJSON_AddStringToObject(crash,"image_error",esp_err_to_name(s_image_error));
    allocation_failure_t current=read_failure();
    cJSON_AddBoolToObject(crash,"allocation_failed",current.magic!=0);
    cJSON_AddNumberToObject(crash,"allocation_bytes",current.bytes);
    add_hex(crash,"allocation_caps",current.caps);
    cJSON_AddBoolToObject(crash,"previous_allocation_failed",s_previous_failure.magic!=0);
    cJSON_AddNumberToObject(crash,"previous_allocation_bytes",s_previous_failure.bytes);
    add_hex(crash,"previous_allocation_caps",s_previous_failure.caps);
    if (!s_present) return;
    cJSON_AddStringToObject(crash,"task",s_summary.exc_task);
    cJSON_AddStringToObject(crash,"reason",s_reason);
    add_hex(crash,"pc",s_summary.exc_pc);
    cJSON_AddNumberToObject(crash,"exception_cause",s_summary.ex_info.exc_cause);
    add_hex(crash,"exception_address",s_summary.ex_info.exc_vaddr);
    cJSON_AddStringToObject(crash,"app_elf_sha256",(char*)s_summary.app_elf_sha256);
    cJSON_AddBoolToObject(crash,"backtrace_corrupted",s_summary.exc_bt_info.corrupted);
    cJSON *trace=cJSON_AddArrayToObject(crash,"backtrace");
    for (unsigned i=0;i<s_summary.exc_bt_info.depth && i<16;++i) {
        char text[12]; snprintf(text,sizeof(text),"0x%08lx",(unsigned long)s_summary.exc_bt_info.bt[i]);
        cJSON_AddItemToArray(trace,cJSON_CreateString(text));
    }
}
