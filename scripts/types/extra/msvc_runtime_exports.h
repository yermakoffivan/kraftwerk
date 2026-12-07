/* Exports of the MSVC runtime (vcruntime140, ucrtbase) that no SDK header
   declares; parsed last with the Windows headers by scripts/types/generate.py; what only
   this file declares gets no header. */
#include <stdio.h>
#include <stdarg.h>
void __cdecl _invalid_parameter_noinfo(void);
void __cdecl _invalid_parameter_noinfo_noreturn(void);
void __cdecl terminate(void);
void __cdecl __std_exception_copy(const void *from, void *to);
void __cdecl __std_exception_destroy(void *data);
void __cdecl __std_terminate(void);
void __cdecl __std_type_info_destroy_list(void *root);
const char *__cdecl __std_type_info_name(void *data, void *root);
int __cdecl __std_type_info_compare(const void *left, const void *right);
size_t __cdecl __std_type_info_hash(const void *data);
void __cdecl _CxxThrowException(void *exception_object, void *throw_info);
int __cdecl __CxxFrameHandler3(void *record, void *frame, void *context, void *dispatch);
int __cdecl __CxxFrameHandler4(void *record, void *frame, void *context, void *dispatch);
int __cdecl __GSHandlerCheck(void *record, void *frame, void *context, void *dispatch);
void **__cdecl __current_exception(void);
void **__cdecl __current_exception_context(void);
int *__cdecl __processing_throw(void);
void *__cdecl __RTDynamicCast(void *object, long vfdelta, void *src_type, void *target_type, int is_reference);
void *__cdecl __RTtypeid(void *object);
void __cdecl __report_rangecheckfailure(void);
void __cdecl _purecall(void);
char **__cdecl __p__acmdln(void);
wchar_t **__cdecl __p__wcmdln(void);
int *__cdecl __p___argc(void);
char ***__cdecl __p___argv(void);
wchar_t ***__cdecl __p___wargv(void);
int __cdecl _initialize_onexit_table(void *table);
int __cdecl _register_onexit_function(void *table, void *function);
int __cdecl _execute_onexit_table(void *table);
int __cdecl _crt_atexit(void *function);
int __cdecl _initialize_narrow_environment(void);
int __cdecl _initialize_wide_environment(void);
int __cdecl _configure_narrow_argv(int mode);
int __cdecl _configure_wide_argv(int mode);
void __cdecl _set_app_type(int type);
int __cdecl _set_new_mode(int mode);
int __cdecl _seh_filter_exe(unsigned long code, void *exception_pointers);
int __cdecl _seh_filter_dll(unsigned long code, void *exception_pointers);
void __cdecl _cexit(void);
void __cdecl _c_exit(void);
int __cdecl _initterm_e(void *first, void *last);
void __cdecl _initterm(void *first, void *last);
