/* Non-activating, per-monitor saver clock. Glyphs are rasterized into a
 * premultiplied layered surface; the wallpaper video itself is untouched. */
#define UNICODE
#define _UNICODE
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <wchar.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  int x, y, w, h;
  wchar_t current[40], previous[40], date[128];
  ULONGLONG changed;
  int initialized;
} Clock;

static void mask_text(HDC dc, int w, int h, const wchar_t *date,
                      const wchar_t *time) {
  RECT all = {0, 0, w, h};
  HBRUSH black = CreateSolidBrush(RGB(0, 0, 0));
  FillRect(dc, &all, black); DeleteObject(black);
  SetBkMode(dc, TRANSPARENT); SetTextColor(dc, RGB(255,255,255));
  int big = h * 62 / 100, small = h * 14 / 100;
  HFONT label = CreateFontW(-small, 0, 0, 0, FW_MEDIUM, FALSE, FALSE, FALSE,
      DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
      ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Inter");
  HFONT clock = CreateFontW(-big, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
      DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
      ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Nunito");
  HGDIOBJ original = SelectObject(dc, label);
  RECT date_rect = {0, h * 3 / 100, w, h * 25 / 100};
  DrawTextW(dc, date, -1, &date_rect, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
  SelectObject(dc, clock);
  RECT time_rect = {0, h * 19 / 100, w, h * 98 / 100};
  DrawTextW(dc, time, -1, &time_rect, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
  SelectObject(dc, original); DeleteObject(clock); DeleteObject(label);
}

static void paint_clock(HWND hwnd, Clock *c, int animate) {
  SYSTEMTIME now; GetLocalTime(&now);
  wchar_t time[40] = {0}, date[128] = {0};
  GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, TIME_NOSECONDS, &now, NULL, time, 40);
  GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &now, L"dddd, d MMMM", date, 128, NULL);
  if (!c->initialized) { wcscpy(c->current,time); wcscpy(c->previous,time); c->initialized=1; }
  if (wcscmp(time,c->current)) {
    wcscpy(c->previous,c->current); wcscpy(c->current,time); c->changed=GetTickCount64();
  }
  int changed = wcscmp(date,c->date) != 0;
  if (changed) wcscpy(c->date,date);
  ULONGLONG elapsed = c->changed ? GetTickCount64()-c->changed : 1000;
  if (animate && !changed && !c->changed) return;
  if (elapsed >= 420) { wcscpy(c->previous,c->current); c->changed=0; }
  HDC screen=GetDC(NULL), a=CreateCompatibleDC(screen), b=CreateCompatibleDC(screen);
  BITMAPINFO bi; memset(&bi,0,sizeof bi); bi.bmiHeader.biSize=sizeof(BITMAPINFOHEADER);
  bi.bmiHeader.biWidth=c->w; bi.bmiHeader.biHeight=-c->h; bi.bmiHeader.biPlanes=1;
  bi.bmiHeader.biBitCount=32; bi.bmiHeader.biCompression=BI_RGB;
  unsigned char *pa=NULL,*pb=NULL;
  HBITMAP ba=CreateDIBSection(screen,&bi,DIB_RGB_COLORS,(void**)&pa,NULL,0);
  HBITMAP bb=CreateDIBSection(screen,&bi,DIB_RGB_COLORS,(void**)&pb,NULL,0);
  if (!ba || !bb || !pa || !pb) goto cleanup;
  HGDIOBJ oa=SelectObject(a,ba), ob=SelectObject(b,bb);
  mask_text(a,c->w,c->h,c->date,c->current);
  mask_text(b,c->w,c->h,c->date,c->previous);
  GdiFlush();
  double t = elapsed >= 420 ? 1.0 : (double)elapsed / 420.0;
  t=t*t*(3.0-2.0*t);
  for (size_t i=0, n=(size_t)c->w*c->h; i<n; i++) {
    unsigned char alpha=(unsigned char)(pa[4*i]*t+pb[4*i]*(1.0-t));
    /* Date is white; the large digits have a subtle cool silver gradient. */
    int y=(int)(i/(size_t)c->w);
    if (y >= c->h*19/100) alpha=(unsigned char)((unsigned int)alpha*190/255);
    int shade=y < c->h*19/100 ? 255 : 255 - 22*(y-c->h*19/100)/(c->h*81/100+1);
    pa[4*i]=(unsigned char)(alpha*(shade+255)/2/255);
    pa[4*i+1]=(unsigned char)(alpha*(shade+248)/2/255);
    pa[4*i+2]=(unsigned char)(alpha*shade/255);
    pa[4*i+3]=alpha;
  }
  POINT dst={c->x,c->y}, src={0,0}; SIZE size={c->w,c->h};
  BLENDFUNCTION blend={AC_SRC_OVER,0,255,AC_SRC_ALPHA};
  UpdateLayeredWindow(hwnd,screen,&dst,&size,a,&src,0,&blend,ULW_ALPHA);
  SelectObject(a,oa); SelectObject(b,ob);
cleanup:
  if(ba) DeleteObject(ba); if(bb) DeleteObject(bb);
  if(a) DeleteDC(a); if(b) DeleteDC(b); if(screen) ReleaseDC(NULL,screen);
}

static LRESULT CALLBACK clock_proc(HWND hwnd,UINT msg,WPARAM wp,LPARAM lp) {
  Clock *c=(Clock*)GetWindowLongPtrW(hwnd,GWLP_USERDATA);
  if(msg==WM_NCCREATE) { c=(Clock*)((CREATESTRUCTW*)lp)->lpCreateParams; SetWindowLongPtrW(hwnd,GWLP_USERDATA,(LONG_PTR)c); }
  if(msg==WM_TIMER && c) { paint_clock(hwnd,c,1); return 0; }
  if(msg==WM_NCHITTEST) return HTTRANSPARENT;
  if(msg==WM_ERASEBKGND) return 1;
  if(msg==WM_DESTROY) { KillTimer(hwnd,1); free(c); SetWindowLongPtrW(hwnd,GWLP_USERDATA,0); return 0; }
  return DefWindowProcW(hwnd,msg,wp,lp);
}

HWND clock_create(HWND owner,int x,int y,int width,int height) {
  HINSTANCE instance=GetModuleHandleW(NULL);
  WNDCLASSW cls={0}; cls.lpfnWndProc=clock_proc; cls.hInstance=instance; cls.lpszClassName=L"AppleEcosystemSaverClock";
  RegisterClassW(&cls);
  Clock *c=calloc(1,sizeof *c); if(!c) return NULL;
  c->w=width*3/4; c->h=height*20/100; c->x=x+(width-c->w)/2; c->y=y+height*7/100;
  HWND hwnd=CreateWindowExW(WS_EX_LAYERED|WS_EX_TRANSPARENT|WS_EX_NOACTIVATE|WS_EX_TOOLWINDOW,
      cls.lpszClassName,L"Saver clock",WS_POPUP,c->x,c->y,c->w,c->h,owner,NULL,instance,c);
  if(!hwnd) { free(c); return NULL; }
  paint_clock(hwnd,c,0); SetTimer(hwnd,1,33,NULL); return hwnd;
}

void clock_show(HWND hwnd,int show) {
  if(!hwnd) return;
  if(show) { Clock *c=(Clock*)GetWindowLongPtrW(hwnd,GWLP_USERDATA); if(c) paint_clock(hwnd,c,0);
    SetWindowPos(hwnd,HWND_TOPMOST,0,0,0,0,SWP_NOMOVE|SWP_NOSIZE|SWP_NOACTIVATE|SWP_SHOWWINDOW); }
  else ShowWindow(hwnd,SW_HIDE);
}

void clock_destroy(HWND hwnd) { if(hwnd) DestroyWindow(hwnd); }
