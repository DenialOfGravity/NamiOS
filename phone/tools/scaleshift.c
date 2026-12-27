// scaleshift: where the scaler (IOSurfaceAccelerator) puts a picture, in source pixels, against a centre-aligned scale.
#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurfaceRef.h>
#include <dlfcn.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
typedef void *Acc;
static int (*mk)(CFAllocatorRef, CFDictionaryRef, Acc *);
static int (*xf)(Acc, IOSurfaceRef, IOSurfaceRef, CFDictionaryRef, void *);
static void n(CFMutableDictionaryRef d, CFStringRef k, long v){ CFNumberRef x=CFNumberCreate(0,kCFNumberLongType,&v); CFDictionarySetValue(d,k,x); CFRelease(x); }
static IOSurfaceRef surf(int w,int h,int yuv){
	CFMutableDictionaryRef d=CFDictionaryCreateMutable(0,0,&kCFTypeDictionaryKeyCallBacks,&kCFTypeDictionaryValueCallBacks);
	n(d,kIOSurfaceWidth,w); n(d,kIOSurfaceHeight,h); n(d,kIOSurfacePixelFormat,yuv?'420v':'BGRA');
	if(!yuv){ n(d,kIOSurfaceBytesPerElement,4); n(d,kIOSurfaceBytesPerRow,(w*4+63)&~63); }
	else {
		long b=(w+63)&~63, o1=(b*h+16383)&~16383L; CFMutableArrayRef a=CFArrayCreateMutable(0,2,&kCFTypeArrayCallBacks);
		for(int p=0;p<2;p++){ CFMutableDictionaryRef q=CFDictionaryCreateMutable(0,0,&kCFTypeDictionaryKeyCallBacks,&kCFTypeDictionaryValueCallBacks);
			n(q,kIOSurfacePlaneWidth,w>>p); n(q,kIOSurfacePlaneHeight,h>>p); n(q,kIOSurfacePlaneBytesPerRow,b); n(q,kIOSurfacePlaneOffset,p?o1:0);
			n(q,kIOSurfacePlaneSize,b*(h>>p)); n(q,kIOSurfacePlaneBytesPerElement,p+1); CFArrayAppendValue(a,q); CFRelease(q);}
		CFDictionarySetValue(d,kIOSurfacePlaneInfo,a); CFRelease(a); n(d,kIOSurfaceAllocSize,o1+b*(h/2)+16384);
	}
	IOSurfaceRef s=IOSurfaceCreate(d); CFRelease(d); return s;
}
#define PX 64.0
#define PY 72.0
static void draw(IOSurfaceRef s,int yuv,int w,int h){
	IOSurfaceLock(s,0,0);
	uint8_t*y=yuv?IOSurfaceGetBaseAddressOfPlane(s,0):IOSurfaceGetBaseAddress(s); size_t b=yuv?IOSurfaceGetBytesPerRowOfPlane(s,0):IOSurfaceGetBytesPerRow(s);
	for(int j=0;j<h;j++)for(int i=0;i<w;i++){ int v=(int)lround(126+45*sin(2*M_PI*i/PX)+45*sin(2*M_PI*j/PY));
		if(yuv)y[j*b+i]=v; else {uint8_t*p=y+j*b+i*4;p[0]=p[1]=p[2]=v;p[3]=255;} }
	if(yuv){uint8_t*c=IOSurfaceGetBaseAddressOfPlane(s,1);size_t cb=IOSurfaceGetBytesPerRowOfPlane(s,1);
		for(int j=0;j<h/2;j++)for(int i=0;i<w/2;i++){c[j*cb+2*i]=(int)lround(128+40*sin(2*M_PI*(2*i+.0)/PX));c[j*cb+2*i+1]=(int)lround(128+40*sin(2*M_PI*(2*j+.5)/PY));}}
	IOSurfaceUnlock(s,0,0);
}
/* phase of a sine of period P source pixels along an axis -> displacement in source pixels (+ = right/down) */
static double ph(const uint8_t*p,size_t b,int bpp,int off,int w,int h,double step,double P,int vert,double c0){
	double a=0,q=0; int per=(int)lround(P/step), N=vert?h:w; N=N/per*per; int m0=per, m1=N-per;   /* whole periods, edges left out */
	for(int j=vert?m0:h/4;j<(vert?m1:h*3/4);j++)for(int i=vert?w/4:m0;i<(vert?w*3/4:m1);i++){
		double x=((vert?j:i)+.5)*step-.5+c0, v=p[j*b+i*bpp+off]; a+=v*sin(2*M_PI*x/P); q+=v*cos(2*M_PI*x/P); }
	return -atan2(q,a)*P/(2*M_PI);
}
static void run(Acc acc,int sy,int sw,int sh,int dy,int dw,int dh){
	IOSurfaceRef s=surf(sw,sh,sy),d=surf(dw,dh,dy); if(!s||!d){printf("no surface\n");return;}
	draw(s,sy,sw,sh); int r=xf(acc,s,d,NULL,NULL); IOSurfaceLock(d,1,0);
	const uint8_t*p=dy?IOSurfaceGetBaseAddressOfPlane(d,0):IOSurfaceGetBaseAddress(d); size_t b=dy?IOSurfaceGetBytesPerRowOfPlane(d,0):IOSurfaceGetBytesPerRow(d);
	int bpp=dy?1:4; double kx=(double)sw/dw, ky=(double)sh/dh;
	printf("%s %4dx%-4d -> %s %4dx%-4d ret %#x  luma x %+.3f y %+.3f",sy?"420v":"BGRA",sw,sh,dy?"420v":"BGRA",dw,dh,r,ph(p,b,bpp,0,dw,dh,kx,PX,0,0),ph(p,b,bpp,0,dw,dh,ky,PY,1,0));
	if(sy&&dy){const uint8_t*c=IOSurfaceGetBaseAddressOfPlane(d,1);size_t cb=IOSurfaceGetBytesPerRowOfPlane(d,1);
		/* chroma sample i is drawn as luma position 2i (x) and 2j+.5 (y); on a centred grid it would sit at 2i+.5 */
		printf("  chroma x %+.3f y %+.3f",ph(c,cb,2,0,dw/2,dh/2,2*kx,PX,0,0)-0.5*0,ph(c,cb,2,1,dw/2,dh/2,2*ky,PY,1,0));}
	printf("\n"); IOSurfaceUnlock(d,1,0); CFRelease(s);CFRelease(d);
}
int main(void){
	void*l=dlopen("/System/Library/PrivateFrameworks/IOSurfaceAccelerator.framework/IOSurfaceAccelerator",2);
	mk=(void*)dlsym(l,"IOSurfaceAcceleratorCreate"); xf=(void*)dlsym(l,"IOSurfaceAcceleratorTransferSurface");
	Acc a=0; int r=mk?mk(0,0,&a):-1; if(!a||!xf){printf("no accelerator %#x\n",r);return 1;}
	int c[][6]={{1,1920,1080,1,1920,1080},{1,1920,1080,1,1280,720},{1,1920,1080,1,960,540},{1,1280,720,1,1920,1080},{1,1920,1080,0,1920,1080},{1,1920,1080,0,960,540},{0,1920,1080,0,960,540},{0,1280,720,0,1920,1080},{0,1920,1080,1,1920,1080}};
	for(unsigned i=0;i<sizeof c/sizeof*c;i++)run(a,c[i][0],c[i][1],c[i][2],c[i][3],c[i][4],c[i][5]);
	return 0;
}
