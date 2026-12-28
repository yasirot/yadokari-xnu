// SPDX-License-Identifier: MIT
/*
 * installd と同じ部品 (InstalledContentLibrary) で、.app の署名が受け入れられるかを、iOS の小さな環境 (sigprobe.ps1) で確かめる。
 *   installd APP [APP...]
 * カーネルは名前が「installd」のプロセスにだけ答えを変える (macf_ydk.c の ydk_osvariant_status と call 96) ので、実行ファイルをその名前で
 * 置く。ほかの名前で置けば、変えていない時の答えになる。_installd (33) が /etc/passwd と /etc/master.passwd に要る
 */
#include <stdbool.h>
#include <stddef.h>
typedef void*id; typedef void*SEL; typedef const void*cf;
int printf(const char*,...); int setvbuf(void*,char*,int,unsigned long); extern void*__stdoutp; unsigned long strlen(const char*);
void*dlopen(const char*,int); void*dlsym(void*,const char*); char*dlerror(void);
static void*(*cls)(const char*); static SEL(*S)(const char*); static void*msg;
#define SEND(r,...) ((r(*)(__VA_ARGS__))msg)
static void show(const char*t,cf o){ static char b[6000]; void*c=dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation",2); cf d=o?((cf(*)(cf))dlsym(c,"CFCopyDescription"))(o):0;
 if(d&&((unsigned char(*)(cf,char*,long,unsigned))dlsym(c,"CFStringGetCString"))(d,b,sizeof b,0x08000100)) printf("POL %s: %s\n",t,b); else printf("POL %s: (nil)\n",t);}
int main(int n,char**v){
 setvbuf(__stdoutp,0,2,0);
 void*o=dlopen("/usr/lib/libobjc.A.dylib",2),*f=dlopen("/System/Library/PrivateFrameworks/InstalledContentLibrary.framework/InstalledContentLibrary",2),*c=dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation",2);
 if(!f){printf("POL dlopen %s\n",dlerror());return 2;}
 cls=dlsym(o,"objc_getClass");S=dlsym(o,"sel_registerName");msg=dlsym(o,"objc_msgSend");
 bool(*osv)(const char*)=dlsym((void*)-2,"os_variant_allows_internal_security_policies"),(*oic)(const char*)=dlsym((void*)-2,"os_variant_has_internal_content");
 printf("POL os_variant allows=%d internal_content=%d\n",osv?osv("com.apple.MobileInstallation"):-1,oic?oic("com.apple.MobileInstallation"):-1);
 id d=SEND(id,id,SEL)(cls("MIDaemonConfiguration"),S("sharedInstance"));
 printf("POL config %d\n",d!=0); if(d) printf("POL enforcementDisabled=%d localUnrestricted=%d\n",SEND(bool,id,SEL)(d,S("codeSigningEnforcementIsDisabled")),SEND(bool,id,SEL)(d,S("localSigningIsUnrestricted")));
 for(int i=1;i<n;i++){ cf u=((cf(*)(cf,const char*,long,bool))dlsym(c,"CFURLCreateFromFileSystemRepresentation"))(0,v[i],(long)strlen(v[i]),true); cf e=0;
  id b=SEND(id,id,SEL,cf,cf*)(cls("MIExecutableBundle"),S("bundleForURL:error:"),u,&e); if(!b){show("bundle error",e);continue;}
  id s=SEND(id,id,SEL,bool,bool,bool,bool,bool,cf*)(b,S("codeSigningInfoByValidatingResources:performingOnlineAuthorization:ignoringCachedSigningInfo:checkingTrustCacheIfApplicable:skippingProfileIDValidation:error:"),true,false,true,true,false,&e);
  printf("POL %s 署名 %s\n",v[i],s?"合格":"断られた"); if(!s) show("error",e); else { printf("POL codeSignerType=%lu\n",SEND(unsigned long,id,SEL)(s,S("codeSignerType"))); show("info",s);} }
 return 0; }
