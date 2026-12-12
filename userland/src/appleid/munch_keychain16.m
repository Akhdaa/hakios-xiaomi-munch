/* munch: from buhuo666/xiaomi-pad5-nabu-ipad-os userland/common-mainline/nabu_keychain16.m (MIT, (c) 2026 buhuo666 and project contributors; see src/appleid/LICENSE.nabu). */
/* GPU389 KC1: Nabu software-keybag credential storage. Adapted from
 * NX789J inject_store26.m PART 3; 20F66 account writes occur in accountsd.
 * Credential values remain in Keychain; no value is logged.
 */
#import <Foundation/Foundation.h>
#import <Security/Security.h>
#ifdef NABU_KEYCHAIN_TEST
#import <LocalAuthentication/LocalAuthentication.h>
#endif
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <os/log.h>
static CFDictionaryRef adjusted(CFDictionaryRef attrs) {
    CFTypeRef acl=CFDictionaryGetValue(attrs,kSecAttrAccessControl);
    CFTypeRef protection=CFDictionaryGetValue(attrs,kSecAttrAccessible);
    if(!acl && (!protection || !CFEqual(protection,kSecAttrAccessibleWhenPasscodeSetThisDeviceOnly)))return NULL;
    CFMutableDictionaryRef copy=CFDictionaryCreateMutableCopy(NULL,0,attrs);
    CFDictionaryRemoveValue(copy,kSecAttrAccessControl);
    CFDictionarySetValue(copy,kSecAttrAccessible,kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly);
    return copy;
}
#ifndef NABU_KEYCHAIN_TEST
static OSStatus (*original_add)(CFDictionaryRef,CFTypeRef *);
static OSStatus (*original_update)(CFDictionaryRef,CFDictionaryRef);
static _Thread_local unsigned in_call;
static OSStatus item_add(CFDictionaryRef attrs,CFTypeRef *result) {
    if(in_call)return original_add(attrs,result);
    ++in_call;CFDictionaryRef mapped=adjusted(attrs);
    OSStatus status=original_add(mapped?mapped:attrs,result);
    if(mapped){CFRelease(mapped);os_log(OS_LOG_DEFAULT,"NABU KC16 add mapped=1 status=%{public}d",(int)status);}
    --in_call;return status;
}
static OSStatus item_update(CFDictionaryRef query,CFDictionaryRef attrs) {
    if(in_call)return original_update(query,attrs);
    ++in_call;CFDictionaryRef mapped=adjusted(attrs);
    OSStatus status=original_update(query,mapped?mapped:attrs);
    if(mapped){CFRelease(mapped);os_log(OS_LOG_DEFAULT,"NABU KC16 update mapped=1 status=%{public}d",(int)status);}
    --in_call;return status;
}
int nabu_keychain16_install(void) {
    void *engine=dlopen("/var/jb/usr/lib/libellekit.dylib",RTLD_NOW|RTLD_LOCAL);
    void (*hook)(void *,void *,void **)=engine?dlsym(engine,"MSHookFunction"):NULL;
    if(!hook){os_log_error(OS_LOG_DEFAULT,"NABU KC16 hook engine unavailable");return 1;}
    hook((void *)SecItemAdd,(void *)item_add,(void **)&original_add);
    hook((void *)SecItemUpdate,(void *)item_update,(void **)&original_update);
    os_log(OS_LOG_DEFAULT,"NABU KC16 installed=2 revision=2 proc=%{public}s",getprogname());
    return 0;
}
static int wants_kc_compat(const char *p) {
    return p && (!strcmp(p,"accountsd") || !strcmp(p,"akd") || !strcmp(p,"appleaccountd") ||
        !strcmp(p,"AppStore") || !strcmp(p,"appstored") || !strcmp(p,"amsaccountsd") ||
        !strcmp(p,"amsengagementd") || !strcmp(p,"storekitd") || !strcmp(p,"itunesstored"));
}
__attribute__((constructor)) static void initialize(void) {
    if(wants_kc_compat(getprogname()))nabu_keychain16_install();
}
#else
static BOOL require_success;
static int exercise(NSString *kind,BOOL mapping) {
    NSString *service=[@"org.nabu.keychain389.test." stringByAppendingString:NSUUID.UUID.UUIDString];
    NSDictionary *query=@{(__bridge id)kSecClass:(__bridge id)kSecClassGenericPassword,
        (__bridge id)kSecAttrService:service,(__bridge id)kSecAttrAccount:@"synthetic"};
    NSMutableDictionary *attrs=[query mutableCopy];
    LAContext *context=[LAContext new];context.interactionNotAllowed=YES;
    attrs[(__bridge id)kSecUseAuthenticationContext]=context;
    attrs[(__bridge id)kSecValueData]=[@"synthetic-value-389" dataUsingEncoding:NSUTF8StringEncoding];
    CFErrorRef error=NULL;SecAccessControlRef acl=NULL;
    if([kind isEqual:@"acl"]){
        acl=SecAccessControlCreateWithFlags(NULL,kSecAttrAccessibleWhenUnlockedThisDeviceOnly,kSecAccessControlUserPresence,&error);
        if(!acl){printf("KC389 acl_create=%ld\n",error?(long)CFErrorGetCode(error):0L);if(error)CFRelease(error);return 10;}
        attrs[(__bridge id)kSecAttrAccessControl]=(__bridge id)acl;
    }else attrs[(__bridge id)kSecAttrAccessible]=(__bridge id)([kind isEqual:@"passcode"]?kSecAttrAccessibleWhenPasscodeSetThisDeviceOnly:kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly);
    CFDictionaryRef mapped=mapping?adjusted((__bridge CFDictionaryRef)attrs):NULL;
    BOOL mappingCorrect=!mapped || (CFDictionaryGetCount(mapped)==CFDictionaryGetCount((__bridge CFDictionaryRef)attrs) &&
        CFEqual(CFDictionaryGetValue(mapped,kSecValueData),(__bridge CFDataRef)attrs[(__bridge id)kSecValueData]) &&
        !CFDictionaryContainsKey(mapped,kSecAttrAccessControl));
    OSStatus add=SecItemAdd(mapped?mapped:(__bridge CFDictionaryRef)attrs,NULL);
    NSMutableDictionary *read=[query mutableCopy];read[(__bridge id)kSecReturnData]=@YES;read[(__bridge id)kSecUseAuthenticationContext]=context;
    CFTypeRef result=NULL;OSStatus got=add==0?SecItemCopyMatching((__bridge CFDictionaryRef)read,&result):add;
    BOOL equal=result && CFEqual(result,(__bridge CFDataRef)attrs[(__bridge id)kSecValueData]);
    OSStatus removed=SecItemDelete((__bridge CFDictionaryRef)query);
    printf("KC389 kind=%s mapping=%d add=%d read=%d equal=%d delete=%d copy_ok=%d uid=%u\n",kind.UTF8String,mapping,(int)add,(int)got,equal,(int)removed,mappingCorrect,getuid());
    if(result)CFRelease(result);if(mapped)CFRelease(mapped);if(acl)CFRelease(acl);
    return (mapping||require_success)?(add||got||!equal||removed||!mappingCorrect):0;
}
int main(int argc,char **argv){if(setgid(501)||setuid(501))return 2;@autoreleasepool{
    if(argc==2){
        void *library=dlopen(argv[1],RTLD_NOW|RTLD_LOCAL);
        int (*install)(void)=library?dlsym(library,"nabu_keychain16_install"):NULL;
        if(!install || install())return 3;
        require_success=YES;
    }
    int result=0;
    for(NSString *kind in @[@"ordinary",@"acl",@"passcode"]){result|=exercise(kind,NO);result|=exercise(kind,YES);}
    return result?1:0;
}}
#endif
