#define WIN32_LEAN_AND_MEAN
#include "scroll-query-probe.h"
#include <stdio.h>
#include <string.h>
#include <tlhelp32.h>

#ifndef IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT
#define IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT 13
#endif

typedef struct {
    DWORD attributes;
    DWORD dll_name_rva;
    DWORD module_handle_rva;
    DWORD import_address_table_rva;
    DWORD import_name_table_rva;
    DWORD bound_import_address_table_rva;
    DWORD unload_information_table_rva;
    DWORD time_date_stamp;
} ScrollProbeDelayDescriptor;

static HANDLE probe_mapping;
static ScrollProbeResult *probe_result;
static HHOOK wheel_hook_handle;
static HHOOK wheel_return_hook_handle;
typedef FARPROC (WINAPI *GetProcAddressFn)(HMODULE,LPCSTR);
static GetProcAddressFn original_get_proc_address;

static const char *preentry_api_name(const char *name)
{
    static const char *const apis[]={
        "SetWindowSubclass","RemoveWindowSubclass","SetWindowLongA","SetWindowLongW",
        "SetWindowLongPtrA","SetWindowLongPtrW","GetProcAddress"
    };
    size_t i;
    for(i=0;i<sizeof(apis)/sizeof(apis[0]);i++)
        if(strcmp(name,apis[i])==0)return apis[i];
    return NULL;
}

static const char *dynamic_api_name(LPCSTR name)
{
    static const char *const apis[]={
        "SetWindowSubclass","RemoveWindowSubclass","DefSubclassProc",
        "SetWindowLongA","SetWindowLongW","SetWindowLongPtrA","SetWindowLongPtrW",
        "CallWindowProcA","CallWindowProcW","GetWindowLongA","GetWindowLongW",
        "GetWindowLongPtrA","GetWindowLongPtrW"
    };
    size_t i;
    if(!name||!HIWORD(name))return NULL;
    for(i=0;i<sizeof(apis)/sizeof(apis[0]);i++)
        if(strcmp(name,apis[i])==0)return apis[i];
    return NULL;
}

static FARPROC WINAPI traced_get_proc_address(HMODULE module,LPCSTR name)
{
    FARPROC address=original_get_proc_address(module,name);
    DWORD last_error=GetLastError();
    const char *api=dynamic_api_name(name);
    if(probe_result){
        LONG slot=InterlockedIncrement(&probe_result->dynamic_resolution_count)-1;
        if(slot>=0&&slot<SCROLL_PROBE_MAX_DYNAMIC_RESOLUTIONS){
            ScrollProbeDynamicResolution *entry=&probe_result->dynamic_resolutions[slot];
            entry->module_handle=(uintptr_t)module;
            entry->resolved_address=(uintptr_t)address;
            snprintf(entry->api,sizeof(entry->api),"%s",api?api:"");
            entry->is_ordinal=!name||!HIWORD(name);
            entry->ordinal=entry->is_ordinal?LOWORD((ULONG_PTR)name):0;
            if(entry->is_ordinal)
                snprintf(entry->symbol,sizeof(entry->symbol),"#%u",(unsigned)entry->ordinal);
            else snprintf(entry->symbol,sizeof(entry->symbol),"%s",name);
            if(!GetModuleFileNameA(module,entry->module,sizeof(entry->module)))
                snprintf(entry->module,sizeof(entry->module),"<unknown:%lu>",(unsigned long)GetLastError());
        }else probe_result->dynamic_resolution_truncated=TRUE;
    }
    SetLastError(last_error);
    return address;
}

/* Replace ordinary GetProcAddress IAT entries in modules already loaded at
   pre-entry time. Late-loaded modules, delay imports, and direct lookups remain
   outside this intentionally bounded trace. */
static void trace_dynamic_resolutions(const MODULEENTRY32 *module)
{
    BYTE *base=(BYTE *)module->modBaseAddr;
    IMAGE_DOS_HEADER *dos=(IMAGE_DOS_HEADER *)base;
    IMAGE_NT_HEADERS32 *nt;
    IMAGE_DATA_DIRECTORY directory;
    IMAGE_IMPORT_DESCRIPTOR *descriptor;
    DWORD image_size=module->modBaseSize;
    if(!original_get_proc_address){
        HMODULE kernel=GetModuleHandleA("kernel32.dll");
        if(kernel){
            FARPROC symbol=GetProcAddress(kernel,"GetProcAddress");
            if(sizeof(original_get_proc_address)==sizeof(symbol))
                memcpy(&original_get_proc_address,&symbol,sizeof(original_get_proc_address));
        }
    }
    if(!original_get_proc_address||_stricmp(module->szModule,"scroll-query-probe.dll")==0||
       image_size<sizeof(*dos)||dos->e_magic!=IMAGE_DOS_SIGNATURE||dos->e_lfanew<0||
       image_size<sizeof(*nt)||(DWORD)dos->e_lfanew>image_size-sizeof(*nt))return;
    nt=(IMAGE_NT_HEADERS32 *)(base+dos->e_lfanew);
    if(nt->Signature!=IMAGE_NT_SIGNATURE||nt->OptionalHeader.Magic!=IMAGE_NT_OPTIONAL_HDR32_MAGIC)return;
    directory=nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if(!directory.VirtualAddress||directory.VirtualAddress>=image_size)return;
    descriptor=(IMAGE_IMPORT_DESCRIPTOR *)(base+directory.VirtualAddress);
    while(descriptor->Name){
        DWORD original=descriptor->OriginalFirstThunk,resolved=descriptor->FirstThunk;
        SIZE_T limit,index;
        IMAGE_THUNK_DATA32 *names,*addresses;
        if(!original||original>=image_size||!resolved||resolved>=image_size){descriptor++;continue;}
        names=(IMAGE_THUNK_DATA32 *)(base+original);
        addresses=(IMAGE_THUNK_DATA32 *)(base+resolved);
        limit=(image_size-original)/sizeof(*names);
        if((image_size-resolved)/sizeof(*addresses)<limit)limit=(image_size-resolved)/sizeof(*addresses);
        for(index=0;index<limit&&names[index].u1.AddressOfData;index++){
            IMAGE_IMPORT_BY_NAME *import_name;
            DWORD rva=names[index].u1.AddressOfData,old_protection;
            if(IMAGE_SNAP_BY_ORDINAL32(names[index].u1.Ordinal)||rva>=image_size)continue;
            import_name=(IMAGE_IMPORT_BY_NAME *)(base+rva);
            if(image_size-rva<=sizeof(import_name->Hint)||
               !memchr(import_name->Name,'\0',image_size-rva-sizeof(import_name->Hint)))continue;
            if(strcmp((const char *)import_name->Name,"GetProcAddress")!=0)continue;
            if(VirtualProtect(&addresses[index].u1.Function,sizeof(DWORD),PAGE_READWRITE,&old_protection)){
                addresses[index].u1.Function=(DWORD)(uintptr_t)traced_get_proc_address;
                VirtualProtect(&addresses[index].u1.Function,sizeof(DWORD),old_protection,&old_protection);
            }
        }
        descriptor++;
    }
}

/* Inventory ordinary named imports only. This does not observe calls, delay
   imports, late-loaded modules, or addresses resolved at runtime. */
static void record_preentry_imports(const MODULEENTRY32 *module)
{
    BYTE *base=(BYTE *)module->modBaseAddr;
    IMAGE_DOS_HEADER *dos=(IMAGE_DOS_HEADER *)base;
    IMAGE_NT_HEADERS32 *nt;
    IMAGE_DATA_DIRECTORY directory;
    IMAGE_IMPORT_DESCRIPTOR *descriptor;
    SIZE_T descriptor_limit,descriptor_index;
    DWORD image_size=module->modBaseSize;
    if(image_size<sizeof(*dos)||dos->e_magic!=IMAGE_DOS_SIGNATURE||dos->e_lfanew<0||
       image_size<sizeof(*nt)||
       (DWORD)dos->e_lfanew>image_size-sizeof(*nt))return;
    nt=(IMAGE_NT_HEADERS32 *)(base+dos->e_lfanew);
    if(nt->Signature!=IMAGE_NT_SIGNATURE||nt->OptionalHeader.Magic!=IMAGE_NT_OPTIONAL_HDR32_MAGIC)return;
    directory=nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if(!directory.VirtualAddress||directory.VirtualAddress>=image_size)return;
    descriptor=(IMAGE_IMPORT_DESCRIPTOR *)(base+directory.VirtualAddress);
    descriptor_limit=(image_size-directory.VirtualAddress)/sizeof(*descriptor);
    for(descriptor_index=0;descriptor_index<descriptor_limit&&descriptor->Name;descriptor_index++,descriptor++){
        DWORD original=descriptor->OriginalFirstThunk;
        DWORD resolved=descriptor->FirstThunk;
        SIZE_T thunk_limit,thunk_index;
        IMAGE_THUNK_DATA32 *names,*addresses;
        if(!original||original>=image_size||!resolved||resolved>=image_size)continue;
        names=(IMAGE_THUNK_DATA32 *)(base+original);
        addresses=(IMAGE_THUNK_DATA32 *)(base+resolved);
        thunk_limit=(image_size-original)/sizeof(*names);
        if((image_size-resolved)/sizeof(*addresses)<thunk_limit)
            thunk_limit=(image_size-resolved)/sizeof(*addresses);
        for(thunk_index=0;thunk_index<thunk_limit&&names[thunk_index].u1.AddressOfData;thunk_index++){
            IMAGE_IMPORT_BY_NAME *import_name;
            const char *api;
            DWORD rva=names[thunk_index].u1.AddressOfData;
            if(IMAGE_SNAP_BY_ORDINAL32(names[thunk_index].u1.Ordinal)||rva>=image_size)continue;
            import_name=(IMAGE_IMPORT_BY_NAME *)(base+rva);
            if(image_size-rva<=sizeof(import_name->Hint))continue;
            if(!memchr(import_name->Name,'\0',image_size-rva-sizeof(import_name->Hint)))continue;
            api=preentry_api_name((const char *)import_name->Name);
            if(!api)continue;
            {
                DWORD slot=probe_result->preentry_import_count++;
                if(slot<SCROLL_PROBE_MAX_PREENTRY_IMPORTS){
                    ScrollProbePreentryImport *entry=&probe_result->preentry_imports[slot];
                    snprintf(entry->module,sizeof(entry->module),"%s",module->szModule);
                    snprintf(entry->api,sizeof(entry->api),"%s",api);
                    entry->resolved_address=(uintptr_t)addresses[thunk_index].u1.Function;
                }else probe_result->preentry_import_truncated=TRUE;
            }
        }
    }
}

/* Inventory only matching delay-import entries in modules loaded before the
   target resumes. This does not observe whether or when a delay import runs. */
static void record_preentry_delay_imports(const MODULEENTRY32 *module)
{
    BYTE *base=(BYTE *)module->modBaseAddr;
    IMAGE_DOS_HEADER *dos=(IMAGE_DOS_HEADER *)base;
    IMAGE_NT_HEADERS32 *nt;
    IMAGE_DATA_DIRECTORY directory;
    ScrollProbeDelayDescriptor *descriptor;
    DWORD image_size=module->modBaseSize;
    SIZE_T descriptor_limit,descriptor_index;
    if(image_size<sizeof(*dos)||dos->e_magic!=IMAGE_DOS_SIGNATURE||dos->e_lfanew<0||
       image_size<sizeof(*nt)||(DWORD)dos->e_lfanew>image_size-sizeof(*nt))return;
    nt=(IMAGE_NT_HEADERS32 *)(base+dos->e_lfanew);
    if(nt->Signature!=IMAGE_NT_SIGNATURE||nt->OptionalHeader.Magic!=IMAGE_NT_OPTIONAL_HDR32_MAGIC||
       nt->OptionalHeader.NumberOfRvaAndSizes<=IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT)return;
    directory=nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT];
    if(!directory.VirtualAddress||directory.VirtualAddress>=image_size)return;
    descriptor=(ScrollProbeDelayDescriptor *)(base+directory.VirtualAddress);
    descriptor_limit=directory.Size/sizeof(*descriptor);
    if((image_size-directory.VirtualAddress)/sizeof(*descriptor)<descriptor_limit)
        descriptor_limit=(image_size-directory.VirtualAddress)/sizeof(*descriptor);
    for(descriptor_index=0;descriptor_index<descriptor_limit&&descriptor->dll_name_rva;
        descriptor_index++,descriptor++){
        DWORD name_rva,table_rva,index;
        IMAGE_THUNK_DATA32 *names;
        SIZE_T thunk_limit;
        const char *library;
        if(!(descriptor->attributes&1)){
            InterlockedIncrement((volatile LONG *)&probe_result->delay_import_unsupported);
            continue;
        }
        name_rva=descriptor->dll_name_rva;
        table_rva=descriptor->import_name_table_rva;
        if(name_rva>=image_size||table_rva>=image_size||
           !memchr(base+name_rva,'\0',image_size-name_rva))continue;
        library=(const char *)(base+name_rva);
        names=(IMAGE_THUNK_DATA32 *)(base+table_rva);
        thunk_limit=(image_size-table_rva)/sizeof(*names);
        for(index=0;index<thunk_limit&&names[index].u1.AddressOfData;index++){
            IMAGE_IMPORT_BY_NAME *import_name;
            const char *api;
            DWORD rva=names[index].u1.AddressOfData;
            if(IMAGE_SNAP_BY_ORDINAL32(names[index].u1.Ordinal)||rva>=image_size)continue;
            import_name=(IMAGE_IMPORT_BY_NAME *)(base+rva);
            if(image_size-rva<=sizeof(import_name->Hint)||
               !memchr(import_name->Name,'\0',image_size-rva-sizeof(import_name->Hint)))continue;
            api=dynamic_api_name((const char *)import_name->Name);
            if(!api)continue;
            {
                DWORD slot=InterlockedIncrement((volatile LONG *)&probe_result->delay_import_count)-1;
                if(slot<SCROLL_PROBE_MAX_DELAY_IMPORTS){
                    ScrollProbeDelayImport *entry=&probe_result->delay_imports[slot];
                    snprintf(entry->module,sizeof(entry->module),"%s",module->szModule);
                    snprintf(entry->library,sizeof(entry->library),"%s",library);
                    snprintf(entry->api,sizeof(entry->api),"%s",api);
                }else probe_result->delay_import_truncated=TRUE;
            }
        }
    }
}

/* Called by the harness while the disposable target's primary thread is
   suspended. It inventories ordinary/delay imports but does not observe their
   use or dynamically resolved APIs. */
__declspec(dllexport) DWORD WINAPI install_preentry_probe(void)
{
    char name[96];
    DWORD pid=GetCurrentProcessId();
    HANDLE snapshot;
    MODULEENTRY32 module;

    snprintf(name,sizeof(name),SCROLL_PROBE_MAPPING_PREFIX "%lu",(unsigned long)pid);
    probe_mapping=OpenFileMappingA(FILE_MAP_ALL_ACCESS,FALSE,name);
    if(!probe_mapping)return GetLastError();
    probe_result=(ScrollProbeResult *)MapViewOfFile(probe_mapping,FILE_MAP_ALL_ACCESS,0,0,sizeof(*probe_result));
    if(!probe_result){DWORD error=GetLastError();CloseHandle(probe_mapping);probe_mapping=NULL;return error;}
    snapshot=CreateToolhelp32Snapshot(TH32CS_SNAPMODULE|TH32CS_SNAPMODULE32,pid);
    if(snapshot==INVALID_HANDLE_VALUE)probe_result->preentry_module_error=GetLastError();
    else{
        memset(&module,0,sizeof(module));module.dwSize=sizeof(module);
        if(!Module32First(snapshot,&module))probe_result->preentry_module_error=GetLastError();
        else do{
            DWORD slot=probe_result->preentry_module_count++;
            if(slot<SCROLL_PROBE_MAX_PREENTRY_MODULES)
                snprintf(probe_result->preentry_modules[slot],MAX_PATH,"%s",module.szExePath);
            else probe_result->preentry_module_truncated=TRUE;
            record_preentry_imports(&module);
            record_preentry_delay_imports(&module);
            trace_dynamic_resolutions(&module);
        }while(Module32Next(snapshot,&module));
        CloseHandle(snapshot);
    }
    probe_result->preentry_tick=GetTickCount();
    InterlockedExchange(&probe_result->preentry_installed,1);
    return 0;
}

static void resolve_proc_module(uintptr_t address,HMODULE *module,char *path,DWORD path_size,
                                uintptr_t *base,uintptr_t *rva,DWORD *memory_type,DWORD *error)
{
    MEMORY_BASIC_INFORMATION info;
    DWORD size;
    *module=NULL;*path=0;*base=0;*rva=0;*memory_type=0;
    SetLastError(ERROR_SUCCESS);
    if(address&&GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|
        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,(LPCSTR)address,module)){
        *base=(uintptr_t)*module;
    }else{
        *error=GetLastError();
        if(address&&VirtualQuery((LPCVOID)address,&info,sizeof(info))==sizeof(info)){
            *memory_type=info.Type;
            if(info.Type==MEM_IMAGE){
                *module=(HMODULE)info.AllocationBase;
                *base=(uintptr_t)info.AllocationBase;
            }
        }
    }
    if(*module){
        size=GetModuleFileNameA(*module,path,path_size);
        if(size==0&&!*error)*error=GetLastError();
        if(address>=*base)*rva=address-*base;
    }
}

static void record_window_proc(HWND hwnd,ScrollProbeResult *result)
{
    LONG_PTR window_proc=GetWindowLongPtrA(hwnd,GWLP_WNDPROC);
    LONG_PTR class_proc=GetClassLongPtrA(hwnd,GCLP_WNDPROC);
    HMODULE window_module=NULL,class_module=NULL;
    ScrollProbeWindowProc *entry;
    LONG slot=InterlockedIncrement(&result->window_proc_count)-1;
    if(slot<0||slot>=9)return;
    entry=&result->window_procs[slot];
    memset(entry,0,sizeof(*entry));
    entry->hwnd=hwnd;
    entry->window_proc=(uintptr_t)window_proc;
    entry->class_proc=(uintptr_t)class_proc;
    GetClassNameA(hwnd,entry->class_name,sizeof(entry->class_name));
    resolve_proc_module((uintptr_t)window_proc,&window_module,entry->window_module,
        sizeof(entry->window_module),&entry->window_module_base,&entry->window_proc_rva,
        &entry->window_module_type,&entry->window_module_error);
    resolve_proc_module((uintptr_t)class_proc,&class_module,entry->class_module,
        sizeof(entry->class_module),&entry->class_module_base,&entry->class_proc_rva,
        &entry->class_module_type,&entry->class_module_error);
}

static void record_window_proc_chain(HWND target,ScrollProbeResult *result)
{
    HWND hwnd=target,parent;
    LONG depth=0;
    result->window_proc_count=0;
    record_window_proc(hwnd,result);
    for(parent=GetParent(target);parent&&depth<8;parent=GetParent(parent),depth++)
        record_window_proc(parent,result);
}

static void record_wheel_message(HWND hwnd,UINT message,WPARAM wparam,LPARAM lparam,
                                 LONG phase,LRESULT result)
{
    LONG slot=InterlockedIncrement(&probe_result->wheel_count)-1;
    ScrollProbeWheelMessage *event;
    HWND target=probe_result->hwnd,parent;
    LONG depth=0;
    if(slot>=SCROLL_PROBE_MAX_WHEEL_MESSAGES)return;
    event=&probe_result->wheel_messages[slot];
    event->hwnd=hwnd;
    event->message=message;
    event->wParam=wparam;
    event->lParam=lparam;
    event->hook_phase=phase;
    event->result=result;
    event->relation_depth=-1;
    event->class_name[0]='\0';
    for(parent=target;parent&&depth<16;parent=GetParent(parent),depth++){
        if(parent==hwnd){event->relation_depth=depth;break;}
    }
    if(event->relation_depth==-1&&IsChild(target,hwnd))event->relation_depth=-2;
    GetClassNameA(hwnd,event->class_name,sizeof(event->class_name));
}

static LRESULT CALLBACK wheel_hook(int code,WPARAM wparam,LPARAM lparam)
{
    if(code>=0&&probe_result){
        const CWPSTRUCT *call=(const CWPSTRUCT *)lparam;
        if(call->message==WM_MOUSEWHEEL||call->message==WM_MOUSEHWHEEL){
            record_wheel_message(call->hwnd,call->message,call->wParam,call->lParam,0,0);
        }
    }
    return CallNextHookEx(wheel_hook_handle,code,wparam,lparam);
}

static LRESULT CALLBACK wheel_return_hook(int code,WPARAM wparam,LPARAM lparam)
{
    if(code>=0&&probe_result){
        const CWPRETSTRUCT *call=(const CWPRETSTRUCT *)lparam;
        if(call->message==WM_MOUSEWHEEL||call->message==WM_MOUSEHWHEEL)
            record_wheel_message(call->hwnd,call->message,call->wParam,call->lParam,1,call->lResult);
    }
    return CallNextHookEx(wheel_return_hook_handle,code,wparam,lparam);
}

static BOOL module_was_preentry(const MODULEENTRY32 *module)
{
    DWORD i,count=probe_result->preentry_module_count;
    if(count>SCROLL_PROBE_MAX_PREENTRY_MODULES)count=SCROLL_PROBE_MAX_PREENTRY_MODULES;
    for(i=0;i<count;i++)
        if(_stricmp(module->szExePath,probe_result->preentry_modules[i])==0)return TRUE;
    return FALSE;
}

/* Executed inside the disposable FastStone process. In addition to same-process
   scrollbar queries, install the bounded GetProcAddress IAT trace in modules
   loaded since pre-entry; this observes only calls made after this probe stage. */
__declspec(dllexport) DWORD WINAPI run_probe(void)
{
    char name[96];
    ScrollProbeResult *result;
    DWORD pid=GetCurrentProcessId();

    snprintf(name,sizeof(name),SCROLL_PROBE_MAPPING_PREFIX "%lu",(unsigned long)pid);
    if(!probe_result){
        probe_mapping=OpenFileMappingA(FILE_MAP_ALL_ACCESS,FALSE,name);
        if(!probe_mapping)return GetLastError();
        probe_result=(ScrollProbeResult *)MapViewOfFile(probe_mapping,FILE_MAP_ALL_ACCESS,0,0,sizeof(*probe_result));
        if(!probe_result){DWORD error=GetLastError();CloseHandle(probe_mapping);probe_mapping=NULL;return error;}
    }
    result=probe_result;
    {
        HANDLE snapshot=CreateToolhelp32Snapshot(TH32CS_SNAPMODULE|TH32CS_SNAPMODULE32,pid);
        MODULEENTRY32 module;
        if(snapshot==INVALID_HANDLE_VALUE)result->runtime_module_error=GetLastError();
        else{
            memset(&module,0,sizeof(module));module.dwSize=sizeof(module);
            if(!Module32First(snapshot,&module))result->runtime_module_error=GetLastError();
            else do{
                if(!module_was_preentry(&module)){
                    InterlockedIncrement(&result->runtime_late_module_observations);
                    trace_dynamic_resolutions(&module);
                }
            }while(Module32Next(snapshot,&module));
            CloseHandle(snapshot);
        }
    }
    record_window_proc_chain(result->hwnd,result);

    if(!wheel_hook_handle){
        DWORD thread_id=GetWindowThreadProcessId(result->hwnd,NULL);
        HMODULE module=GetModuleHandleA("scroll-query-probe.dll");
        if(thread_id&&module){
            wheel_hook_handle=SetWindowsHookExA(WH_CALLWNDPROC,wheel_hook,module,thread_id);
            if(!wheel_hook_handle)result->hook_error=GetLastError();
        }else result->hook_error=GetLastError();
    }
    if(!wheel_return_hook_handle){
        DWORD thread_id=GetWindowThreadProcessId(result->hwnd,NULL);
        HMODULE module=GetModuleHandleA("scroll-query-probe.dll");
        if(thread_id&&module){
            wheel_return_hook_handle=SetWindowsHookExA(WH_CALLWNDPROCRET,wheel_return_hook,module,thread_id);
            if(!wheel_return_hook_handle)result->return_hook_error=GetLastError();
        }else result->return_hook_error=GetLastError();
    }

    if(result->direct_probe){
        RECT rect;
        WPARAM wp=MAKEWPARAM(0,(WORD)-WHEEL_DELTA);
        LPARAM lp=0;
        InterlockedExchange(&result->wheel_count,0);
        result->direct_before=GetScrollPos(result->hwnd,SB_HORZ);
        if(GetWindowRect(result->hwnd,&rect))
            lp=MAKELPARAM((SHORT)((rect.left+rect.right)/2),(SHORT)((rect.top+rect.bottom)/2));
        result->direct_result=SendMessage(result->hwnd,WM_MOUSEHWHEEL,wp,lp);
        result->direct_after=GetScrollPos(result->hwnd,SB_HORZ);
    }

    result->done=0;
    memset(&result->info,0,sizeof(result->info));
    result->info.cbSize=sizeof(result->info);
    result->info.fMask=SIF_ALL;
    SetLastError(ERROR_SUCCESS);
    result->info_ok=GetScrollInfo(result->hwnd,SB_HORZ,&result->info);
    result->info_error=GetLastError();

    memset(&result->bar,0,sizeof(result->bar));
    result->bar.cbSize=sizeof(result->bar);
    SetLastError(ERROR_SUCCESS);
    result->bar_ok=GetScrollBarInfo(result->hwnd,OBJID_HSCROLL,&result->bar);
    result->bar_error=GetLastError();
    InterlockedExchange(&result->done,1);
    return 0;
}
