/* E24 の続き: 全部の ydkproc から 8 バイトの変数を読み (書かない)、平均と分布を出す。使い方: e24var.exe <パスの一部> 名前=番地(16進)... 。a-b は差 */
#include <windows.h>
#include <tlhelp32.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static int cmp(const void *a, const void *b){ double x=*(const double*)a,y=*(const double*)b; return x<y?-1:x>y; }
int main(int argc,char**argv){
	SetConsoleOutputCP(CP_UTF8);
	int nv=argc-2; static double v[64][4096]; int n=0;
	HANDLE s=CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS,0); PROCESSENTRY32 e={.dwSize=sizeof e};
	for(BOOL ok=Process32First(s,&e);ok&&n<4096;ok=Process32Next(s,&e)){
		if(_stricmp(e.szExeFile,"ydkproc.exe")) continue;
		HANDLE h=OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION|PROCESS_VM_READ,FALSE,e.th32ProcessID); if(!h) continue;
		char p[MAX_PATH]=""; DWORD l=sizeof p; QueryFullProcessImageNameA(h,0,p,&l);
		int good=strstr(p,argv[1])!=NULL;
		for(int i=0;good&&i<nv;i++){ char*q=strchr(argv[i+2],'='); uint64_t a=strtoull(q+1,&q,16),b=0,x=0,y=0; int sz=8; if(*q=='-') b=strtoull(q+1,&q,16); if(*q==':') sz=atoi(q+1); SIZE_T g;
			if(!ReadProcessMemory(h,(void*)(uintptr_t)a,&x,sz,&g)||(b&&!ReadProcessMemory(h,(void*)(uintptr_t)b,&y,sz,&g))){good=0;break;} v[i][n]=(double)(int64_t)(x-y); }
		n+=good; CloseHandle(h);
	}
	printf("%d 個\n%-28s %12s %12s %12s %12s %12s\n",n,"名前","平均","中央","上 10%","上 1%","最大");
	for(int i=0;i<nv&&n;i++){ double t=0; for(int k=0;k<n;k++) t+=v[i][k]; qsort(v[i],n,8,cmp); char nm[64]; snprintf(nm,64,"%.*s",(int)(strchr(argv[i+2],'=')-argv[i+2]),argv[i+2]); printf("%-28s %12.0f %12.0f %12.0f %12.0f %12.0f\n",nm,t/n,v[i][n/2],v[i][n*9/10],v[i][n*99/100],v[i][n-1]); }
}
