// aurorafd.dll — el selector de archivos de Aurora en los programas de Windows (Wine).
//
// scripts/patch-wine.py reenvía aquí las funciones de comdlg32 (GetOpenFileName,
// GetSaveFileName, el objeto FileOpenDialog/FileSaveDialog) y de shell32 (SHBrowseForFolder)
// que abren el diálogo de Wine. Se traduce la petición, se lanza el selector de Aurora y se
// contesta como Windows. Los controles propios del programa (plantillas con OFN_ENABLEHOOK)
// salen después, en una ventana con el diálogo del programa. Lo que aquí no se puede atender
// va a la función original, cuya dirección deja el parche junto a la tabla de exportación.
//
// Se compila para 32 y 64 bits con scripts/build-aurora-wine.sh.
#define UNICODE
#define _UNICODE
#include <initguid.h>
#include <winsock2.h>
#include <windows.h>
#include <commdlg.h>
#include <cderr.h>
#include <dlgs.h>
#include <shlobj.h>
#include <knownfolders.h>
#include <shobjidl.h>

// ---- Memoria y cadenas (sin biblioteca de C++) ----
void *operator new(size_t n) { return HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, n); }
void *operator new[](size_t n) { return HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, n); }
void operator delete(void *p) noexcept { if (p) HeapFree(GetProcessHeap(), 0, p); }
void operator delete[](void *p) noexcept { if (p) HeapFree(GetProcessHeap(), 0, p); }
void operator delete(void *p, size_t) noexcept { ::operator delete(p); }
void operator delete[](void *p, size_t) noexcept { ::operator delete[](p); }
extern "C" void __cxa_pure_virtual() {}

static WCHAR *dupn(const WCHAR *s, int n) {
  WCHAR *r = new WCHAR[n + 1];
  if (r && n) memcpy(r, s, n * sizeof(WCHAR));
  return r;
}
static WCHAR *dup(const WCHAR *s) { return s ? dupn(s, lstrlenW(s)) : NULL; }
static WCHAR *from_mb(const char *s, int n, UINT cp) { // n = -1: hasta el cero
  if (!s) return NULL;
  int k = MultiByteToWideChar(cp, 0, s, n, NULL, 0);
  WCHAR *r = new WCHAR[k + 1];
  MultiByteToWideChar(cp, 0, s, n, r, k);
  return r;
}
static void set(WCHAR *&d, const WCHAR *s) { WCHAR *n = dup(s); delete[] d; d = n; }
static WCHAR *co_dup(const WCHAR *s) {
  if (!s) s = L"";
  size_t n = (lstrlenW(s) + 1) * sizeof(WCHAR);
  WCHAR *r = (WCHAR *)CoTaskMemAlloc(n);
  if (r) memcpy(r, s, n);
  return r;
}

template <class T> struct List { // lista mínima de valores simples
  T *v = NULL;
  int n = 0, cap = 0;
  ~List() { delete[] v; }
  T &add(T x) {
    if (n == cap) {
      T *w = new T[cap = cap ? cap * 2 : 8];
      for (int i = 0; i < n; i++) w[i] = v[i];
      delete[] v;
      v = w;
    }
    return v[n++] = x;
  }
};
struct Strs : List<WCHAR *> {
  ~Strs() { clear(); }
  void clear() { for (int i = 0; i < n; i++) delete[] v[i]; n = 0; }
};

// ---- Funciones originales ----
// Tras el directorio de exportación parcheado: "AURORAFD", cuántas y sus RVA en este orden.
enum { C_OPENA, C_OPENW, C_SAVEA, C_SAVEW, C_CLASS, C_ERROR };
enum { S_BROWSE, S_BROWSEA, S_BROWSEW };
static FARPROC original(const WCHAR *dll, unsigned k) {
  BYTE *m = (BYTE *)LoadLibraryW(dll);
  if (!m) return NULL;
  IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(m + ((IMAGE_DOS_HEADER *)m)->e_lfanew);
  IMAGE_DATA_DIRECTORY *d = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
  for (BYTE *p = m + d->VirtualAddress, *e = p + d->Size - 12; p <= e; p++)
    if (!memcmp(p, "AURORAFD", 8)) {
      DWORD n, r;
      memcpy(&n, p + 8, 4);
      if (k >= n) return NULL;
      memcpy(&r, p + 12 + 4 * k, 4);
      return (FARPROC)(m + r);
    }
  return NULL;
}
#define COMDLG(k) original(L"comdlg32.dll", k)

// El último error de las funciones de aquí, por hilo; 0 = el que diga comdlg32.
static DWORD tls = TLS_OUT_OF_INDEXES;
static void set_error(DWORD e) { TlsSetValue(tls, (void *)(ULONG_PTR)e); }

// ---- Petición al selector ----
typedef char *(CDECL *unix_name_t)(const WCHAR *);
typedef WCHAR *(CDECL *dos_name_t)(const char *);

static WCHAR *to_dos(const char *unixp) {
  dos_name_t f = (dos_name_t)(void *)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "wine_get_dos_file_name");
  WCHAR *t = f ? f(unixp) : NULL, *r = NULL;
  if (!t) return NULL;
  r = dup(t);
  HeapFree(GetProcessHeap(), 0, t);
  // La unidad C: se prefiere a la ruta por Z: (programas que comparan con "C:\users\...").
  return r;
}

struct Request {
  char *b = NULL;
  size_t n = 0, cap = 0;
  Strs files;
  List<char *> choices; // "id\x1fvalor"
  int filter = -1, code = 2;
  char *ans = NULL;
  ~Request() { delete[] b; delete[] ans; }

  void raw(const char *s, size_t k) {
    if (n + k > cap) {
      char *w = new char[cap = (n + k) * 2 + 256];
      if (n) memcpy(w, b, n);
      delete[] b;
      b = w;
    }
    memcpy(b + n, s, k);
    n += k;
  }
  void str(const char *s) { raw(s, lstrlenA(s)); }
  void wide(const WCHAR *s) {
    if (!s) return;
    int k = WideCharToMultiByte(CP_UTF8, 0, s, -1, NULL, 0, NULL, NULL);
    char *t = new char[k + 1];
    WideCharToMultiByte(CP_UTF8, 0, s, -1, t, k, NULL, NULL);
    raw(t, k ? k - 1 : 0);
    delete[] t;
  }
  void label(const WCHAR *s) { // sin la & de la tecla rápida ni el "(*.txt)" que ya se ve
    if (!s) return;
    WCHAR *t = dup(s), *w = t;
    for (const WCHAR *p = s; *p; p++)
      if (*p != '&' || (p[1] == '&' && p++)) *w++ = *p;
    *w = 0;
    wide(t);
    delete[] t;
  }
  void end() { raw("", 1); }
  void put(const char *k, const WCHAR *v) { if (v && *v) { str(k); str("="); wide(v); end(); } }
  void flag(const char *kv) { str(kv); end(); }
  void num(const char *k, int v) { char t[64]; wsprintfA(t, "%s=%d", k, v); flag(t); }

  void dir(const WCHAR *d) {
    unix_name_t f = (unix_name_t)(void *)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "wine_get_unix_file_name");
    WCHAR full[MAX_PATH * 4];
    if (!d || !*d || !f || !GetFullPathNameW(d, MAX_PATH * 4, full, NULL)) return;
    DWORD a = GetFileAttributesW(full);
    if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY)) return;
    char *u = f(full);
    if (!u) return;
    str("dir="); str(u); end();
    HeapFree(GetProcessHeap(), 0, u);
  }

  void filter_add(const WCHAR *name, const WCHAR *spec) {
    str("filter="); label(name); raw("\x1f", 1);
    WCHAR *t = dup(spec ? spec : L"*"), *w = t;
    for (WCHAR *p = t; *p; p++) if (*p != ' ') *w++ = *p;
    *w = 0;
    for (WCHAR *p = t; *p; p++) // "*.*" es todo, también lo que no tiene extensión
      if (p[0] == '*' && p[1] == '.' && p[2] == '*' && (p == t || p[-1] == ';') && (!p[3] || p[3] == ';'))
        MoveMemory(p + 1, p + 3, (lstrlenW(p + 3) + 1) * sizeof(WCHAR));
    wide(t); end();
    delete[] t;
  }

  static DWORD WINAPI reader(void *p) {
    struct Pipe { SOCKET h; Request *r; } *a = (Pipe *)p;
    size_t cap = 4096, n = 0;
    char *buf = new char[cap + 1];
    for (int k; (k = recv(a->h, buf + n, (int)(cap - n), 0)) > 0;) {
      n += k;
      if (n == cap) {
        char *w = new char[(cap *= 2) + 1];
        memcpy(w, buf, n);
        delete[] buf;
        buf = w;
      }
    }
    buf[n] = 0;
    a->r->ans = buf;
    for (char *s = buf; s < buf + n; s += lstrlenA(s) + 1) {
      if (!memcmp(s, "file=", 5)) {
        WCHAR *d = to_dos(s + 5);
        if (d) a->r->files.add(d);
      } else if (!memcmp(s, "filter=", 7)) a->r->filter = atoi_(s + 7);
      else if (!memcmp(s, "choice=", 7)) a->r->choices.add(s + 7);
      else if (!memcmp(s, "exit=", 5)) a->r->code = atoi_(s + 5);
    }
    return 0;
  }
  static int atoi_(const char *s) { int v = 0; while (*s >= '0' && *s <= '9') v = v * 10 + *s++ - '0'; return v; }

  // Dos sockets unidos, [1] heredable. Las tuberías de Wine viven en su servidor y un programa
  // de fuera no las puede usar; los sockets son descriptores de verdad.
  static bool pair(SOCKET *s) {
    WSADATA wd;
    WSAStartup(MAKEWORD(2, 2), &wd); // no se cierra: no cuesta nada tenerlo abierto
    sockaddr_in a = {}, me = {}, peer = {};
    int n = sizeof(a), m = sizeof(a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    s[0] = s[1] = INVALID_SOCKET;
    SOCKET l = socket(AF_INET, SOCK_STREAM, 0);
    if (!bind(l, (sockaddr *)&a, n) && !listen(l, 1) && !getsockname(l, (sockaddr *)&a, &n)) {
      s[0] = socket(AF_INET, SOCK_STREAM, 0);
      if (!connect(s[0], (sockaddr *)&a, n)) s[1] = accept(l, (sockaddr *)&peer, &m);
      getsockname(s[0], (sockaddr *)&me, &n);
    }
    closesocket(l);
    bool ok = s[1] != INVALID_SOCKET && me.sin_port == peer.sin_port; // nadie se coló
    if (ok) {
      SetHandleInformation((HANDLE)s[0], HANDLE_FLAG_INHERIT, 0);
      SetHandleInformation((HANDLE)s[1], HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    } else {
      closesocket(s[0]);
      closesocket(s[1]);
    }
    return ok;
  }

  // 1 aceptado, 0 cancelado, -1 no hay selector. Mientras, el programa sigue pintando.
  int run(HWND owner) {
    HWND top = owner ? GetAncestor(owner, GA_ROOT) : NULL;
    ULONG_PTR x = top ? (ULONG_PTR)GetPropA(top, "__wine_x11_whole_window") : 0;
    if (x) { char t[40]; wsprintfA(t, "parent=x11:%x", (UINT)x); flag(t); }
    flag("fin=1"); // aurora-portal no espera a que se cierre el socket
    SOCKET sv[2];
    if (!pair(sv)) return -1;
    WCHAR exe[600] = L"\\\\?\\unix", env[500];
    DWORD el = GetEnvironmentVariableW(L"AURORA_PORTAL", env, 500);
    lstrcatW(exe, el && el < 500 ? env : L"/usr/libexec/aurora-portal");
    for (WCHAR *p = exe; *p; p++) if (*p == '/') *p = '\\';
    WCHAR cmd[] = L"aurora-portal --selector --fin";
    STARTUPINFOW si = {};
    PROCESS_INFORMATION pi = {};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = si.hStdOutput = (HANDLE)sv[1];
    BOOL ok = CreateProcessW(exe, cmd, NULL, NULL, TRUE, 0, NULL, L"Z:\\", &si, &pi);
    closesocket(sv[1]);
    if (pi.hProcess) CloseHandle(pi.hProcess);
    if (pi.hThread) CloseHandle(pi.hThread);
    for (size_t at = 0; ok && at < n;) {
      int w = send(sv[0], b + at, (int)(n - at), 0);
      if (w <= 0) break;
      at += w;
    }
    shutdown(sv[0], SD_SEND);
    if (!ok) { closesocket(sv[0]); return -1; }
    struct { SOCKET h; Request *r; } a = {sv[0], this};
    HANDLE t = CreateThread(NULL, 0, reader, &a, 0, NULL);
    BOOL was = top ? IsWindowEnabled(top) : FALSE;
    if (was) EnableWindow(top, FALSE);
    BOOL quit = FALSE;
    WPARAM qc = 0;
    while (MsgWaitForMultipleObjects(1, &t, FALSE, INFINITE, QS_ALLINPUT) == WAIT_OBJECT_0 + 1) {
      MSG m;
      while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) {
        if (m.message == WM_QUIT) { quit = TRUE; qc = m.wParam; continue; }
        TranslateMessage(&m);
        DispatchMessageW(&m);
      }
    }
    CloseHandle(t);
    closesocket(sv[0]);
    if (was) { EnableWindow(top, TRUE); SetActiveWindow(top); }
    if (quit) PostQuitMessage((int)qc);
    return code == 0 && files.n ? 1 : code <= 1 ? 0 : -1;
  }
};

static WCHAR last_dir[MAX_PATH * 2]; // como Windows: se vuelve a donde se estuvo

static int name_at(const WCHAR *p) { // dónde empieza el nombre
  int k = 0;
  for (int i = 0; p[i]; i++) if (p[i] == '\\' || p[i] == '/' || (p[i] == ':' && i == 1)) k = i + 1;
  return k;
}
static int ext_at(const WCHAR *p) { // tras el último punto del nombre, o 0
  int k = 0;
  for (int i = name_at(p); p[i]; i++) if (p[i] == '.') k = i + 1;
  return k && p[k] ? k : 0;
}
static void remember(const WCHAR *f) {
  int k = name_at(f);
  if (k > 0 && k < MAX_PATH * 2) { memcpy(last_dir, f, k * sizeof(WCHAR)); last_dir[k] = 0; }
}
static WCHAR *with_ext(WCHAR *f, const WCHAR *ext) { // añade la extensión por omisión si falta
  if (!ext || !*ext || ext_at(f)) return f;
  WCHAR *r = new WCHAR[lstrlenW(f) + lstrlenW(ext) + 2];
  lstrcpyW(r, f);
  if (*ext != '.') lstrcatW(r, L".");
  lstrcatW(r, ext);
  delete[] f;
  return r;
}

// ---- GetOpenFileName / GetSaveFileName ----
// Los controles y avisos del programa. Su diálogo (plantilla) es hijo de un marco que
// contesta a los mensajes CDM_* como lo haría el diálogo de Windows.
struct Hook {
  OPENFILENAMEW *o;
  void *orig; // la estructura del programa (A o W)
  bool ansi;
  HWND frame = NULL, child = NULL;
  const WCHAR *file = NULL;
  int done = -1;

  bool used() { return (o->Flags & OFN_EXPLORER) && (o->Flags & (OFN_ENABLEHOOK | OFN_ENABLETEMPLATE | OFN_ENABLETEMPLATEHANDLE)); }
  bool visible() { return o->Flags & (OFN_ENABLETEMPLATE | OFN_ENABLETEMPLATEHANDLE); }

  LRESULT notify(UINT code) {
    if (!child) return 0;
    OFNOTIFYW n = {};
    n.hdr.hwndFrom = frame;
    n.hdr.code = code;
    n.lpOFN = (OPENFILENAMEW *)orig;
    SetWindowLongPtrW(child, DWLP_MSGRESULT, 0);
    LRESULT r = SendMessageW(child, WM_NOTIFY, 0, (LPARAM)&n);
    LRESULT m = GetWindowLongPtrW(child, DWLP_MSGRESULT);
    return r ? (m ? m : r) : 0;
  }
  LRESULT text(const WCHAR *s, int from, int len, WPARAM cap, LPARAM out) {
    WCHAR *t = s ? dupn(s + from, len) : dup(L"");
    LRESULT r;
    if (ansi) {
      r = WideCharToMultiByte(CP_ACP, 0, t, -1, NULL, 0, NULL, NULL);
      if (out && cap) { WideCharToMultiByte(CP_ACP, 0, t, -1, (char *)out, (int)cap, NULL, NULL); ((char *)out)[cap - 1] = 0; }
    } else {
      r = lstrlenW(t) + 1;
      if (out && cap) lstrcpynW((WCHAR *)out, t, (int)cap);
    }
    delete[] t;
    return r;
  }
  static LRESULT CALLBACK proc(HWND w, UINT m, WPARAM a, LPARAM l) {
    Hook *h = (Hook *)GetWindowLongPtrW(w, GWLP_USERDATA);
    if (!h) return DefWindowProcW(w, m, a, l);
    int k = h->file ? name_at(h->file) : 0;
    switch (m) {
    case CDM_GETFILEPATH: return h->text(h->file, 0, h->file ? lstrlenW(h->file) : 0, a, l);
    case CDM_GETSPEC: return h->text(h->file, k, h->file ? lstrlenW(h->file) - k : 0, a, l);
    case CDM_GETFOLDERPATH:
      if (!h->file) return h->text(last_dir, 0, lstrlenW(last_dir), a, l);
      return h->text(h->file, 0, k > 3 ? k - 1 : k, a, l);
    case CDM_SETCONTROLTEXT: case CDM_HIDECONTROL: case CDM_SETDEFEXT: return 0;
    case WM_COMMAND:
      if (LOWORD(a) == IDOK) { if (!h->notify(CDN_FILEOK)) h->done = 1; return 0; }
      if (LOWORD(a) == IDCANCEL) { h->done = 0; return 0; }
      break;
    case WM_CLOSE: h->done = 0; return 0;
    }
    return DefWindowProcW(w, m, a, l);
  }
  static INT_PTR CALLBACK nada(HWND, UINT, WPARAM, LPARAM) { return FALSE; }

  void create() {
    if (!used()) return;
    WNDCLASSW c = {};
    c.lpfnWndProc = proc;
    c.hInstance = GetModuleHandleW(NULL);
    c.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    c.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    c.lpszClassName = L"AuroraFD";
    RegisterClassW(&c);
    frame = CreateWindowExW(WS_EX_CONTROLPARENT | WS_EX_DLGMODALFRAME, c.lpszClassName, o->lpstrTitle ? o->lpstrTitle : L"Opciones",
                            WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN, 0, 0, 200, 100, o->hwndOwner, NULL, c.hInstance, NULL);
    if (!frame) return;
    SetWindowLongPtrW(frame, GWLP_USERDATA, (LONG_PTR)this);
    DLGPROC p = (o->Flags & OFN_ENABLEHOOK) && o->lpfnHook ? (DLGPROC)o->lpfnHook : nada;
    LPCDLGTEMPLATEW t = NULL;
    DWORD size = 0;
    if (o->Flags & OFN_ENABLETEMPLATEHANDLE) {
      // De GlobalAlloc o de LoadResource (que no dice cuánto mide: hasta donde llega la memoria).
      MEMORY_BASIC_INFORMATION mi;
      t = (LPCDLGTEMPLATEW)GlobalLock((HGLOBAL)o->hInstance);
      if (!t) t = (LPCDLGTEMPLATEW)LockResource(o->hInstance);
      if (t && VirtualQuery(t, &mi, sizeof(mi)) && mi.State == MEM_COMMIT) {
        size_t left = (BYTE *)mi.BaseAddress + mi.RegionSize - (BYTE *)t;
        size = (DWORD)(left < 65536 ? left : 65536);
      }
    } else if (o->Flags & OFN_ENABLETEMPLATE) {
      HRSRC r = ansi ? FindResourceA(o->hInstance, (LPCSTR)((OPENFILENAMEA *)orig)->lpTemplateName, (LPCSTR)RT_DIALOG)
                     : FindResourceW(o->hInstance, o->lpTemplateName, RT_DIALOG);
      t = r ? (LPCDLGTEMPLATEW)LockResource(LoadResource(o->hInstance, r)) : NULL;
      size = r ? SizeofResource(o->hInstance, r) : 0;
    }
    BYTE none[64] = {};
    DLGTEMPLATE *e = (DLGTEMPLATE *)none;
    e->style = WS_CHILD | DS_CONTROL;
    BYTE *copy = NULL;
    if (t && size) { // siempre hijo del marco, aunque la plantilla diga otra cosa
      copy = new BYTE[size];
      memcpy(copy, t, size);
      DWORD *st = ((WORD *)copy)[1] == 0xFFFF ? (DWORD *)(copy + 12) : (DWORD *)copy;
      *st = (*st & ~(WS_POPUP | WS_CAPTION | WS_SYSMENU)) | WS_CHILD | DS_CONTROL;
      e = (DLGTEMPLATE *)copy;
    }
    child = ansi ? CreateDialogIndirectParamA(o->hInstance && !(o->Flags & OFN_ENABLETEMPLATEHANDLE) ? o->hInstance : c.hInstance, e, frame, p, (LPARAM)orig)
                 : CreateDialogIndirectParamW(o->hInstance && !(o->Flags & OFN_ENABLETEMPLATEHANDLE) ? o->hInstance : c.hInstance, e, frame, p, (LPARAM)orig);
    delete[] copy;
    notify(CDN_INITDONE);
    notify(CDN_FOLDERCHANGE);
  }

  // Con el archivo ya elegido: avisos y, si el programa trae controles, su ventana.
  bool accept(const WCHAR *f) {
    file = f;
    if (!child) return true;
    notify(CDN_SELCHANGE);
    notify(CDN_TYPECHANGE);
    if (!visible()) return !notify(CDN_FILEOK);
    RECT r, wr;
    GetWindowRect(child, &r);
    int w = r.right - r.left, h = r.bottom - r.top;
    if (w < 260) w = 260;
    HFONT font = (HFONT)SendMessageW(child, WM_GETFONT, 0, 0);
    HWND b[2];
    for (int i = 0; i < 2; i++) {
      b[i] = CreateWindowExW(0, L"BUTTON", i ? L"Cancelar" : L"Continuar", WS_CHILD | WS_VISIBLE | WS_TABSTOP | (i ? 0 : BS_DEFPUSHBUTTON),
                             w - 220 + i * 108, h + 10, 100, 28, frame, (HMENU)(INT_PTR)(i ? IDCANCEL : IDOK), GetModuleHandleW(NULL), NULL);
      SendMessageW(b[i], WM_SETFONT, (WPARAM)font, 0);
    }
    RECT c = {0, 0, w, h + 48}, wa;
    AdjustWindowRectEx(&c, GetWindowLongW(frame, GWL_STYLE), FALSE, GetWindowLongW(frame, GWL_EXSTYLE));
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    wr = wa;
    if (o->hwndOwner) GetWindowRect(o->hwndOwner, &wr);
    int cw = c.right - c.left, ch = c.bottom - c.top, x = (wr.left + wr.right - cw) / 2, y = (wr.top + wr.bottom - ch) / 2;
    if (y + ch > wa.bottom) y = wa.bottom - ch;
    if (y < wa.top) y = wa.top;
    SetWindowPos(child, NULL, 0, 0, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_SHOWWINDOW);
    SetWindowPos(frame, HWND_TOP, x, y, cw, ch, SWP_SHOWWINDOW);
    HWND top = o->hwndOwner ? GetAncestor(o->hwndOwner, GA_ROOT) : NULL;
    BOOL was = top && IsWindowEnabled(top);
    if (was) EnableWindow(top, FALSE);
    SetFocus(b[0]);
    done = -1;
    MSG m;
    while (done < 0 && GetMessageW(&m, NULL, 0, 0) > 0)
      if (!IsDialogMessageW(frame, &m)) { TranslateMessage(&m); DispatchMessageW(&m); }
    if (done < 0) PostQuitMessage((int)m.wParam);
    if (was) EnableWindow(top, TRUE);
    ShowWindow(frame, SW_HIDE);
    for (int i = 0; i < 2; i++) DestroyWindow(b[i]);
    return done == 1;
  }
  ~Hook() {
    if (child) DestroyWindow(child);
    if (frame) { SetWindowLongPtrW(frame, GWLP_USERDATA, 0); DestroyWindow(frame); }
  }
};

// Rellena la respuesta en `out` (A o W). false: no cabe, con lo que hace falta en `need`.
static int put_text(void *buf, int cap, const WCHAR *s, int len, bool ansi) { // len incluye los ceros
  int k = ansi ? WideCharToMultiByte(CP_ACP, 0, s, len, NULL, 0, NULL, NULL) : len;
  if (!buf || k > cap) return -k;
  if (ansi) WideCharToMultiByte(CP_ACP, 0, s, len, (char *)buf, cap, NULL, NULL);
  else memcpy(buf, s, len * sizeof(WCHAR));
  return k;
}

static BOOL file_name(OPENFILENAMEW *o, void *orig, bool ansi, bool save) {
  set_error(0);
  Hook h{o, orig, ansi};
  h.create();
  bool multi = !save && (o->Flags & OFN_ALLOWMULTISELECT);
  Strs globs; // de cada tipo, para la extensión por omisión
  for (;;) {
    Request q;
    q.put("title", o->lpstrTitle);
    if (save) q.flag("save=1");
    if (multi) q.flag("multi=1");
    const WCHAR *f = o->lpstrFile && *o->lpstrFile ? o->lpstrFile : NULL;
    int k = f ? name_at(f) : 0;
    WCHAR *d = k ? dupn(f, k) : NULL;
    q.dir(k ? d : o->lpstrInitialDir && *o->lpstrInitialDir ? o->lpstrInitialDir : last_dir);
    delete[] d;
    bool glob = false;
    for (const WCHAR *p = f; p && *p; p++) glob |= *p == '*' || *p == '?';
    if (f && !glob) q.put("name", f + k);
    globs.clear();
    for (const WCHAR *p = o->lpstrFilter; p && *p;) {
      const WCHAR *g = p + lstrlenW(p) + 1;
      q.filter_add(p, g);
      globs.add(dup(g));
      p = g + lstrlenW(g) + 1;
    }
    if (globs.n) q.num("current", o->nFilterIndex >= 1 && (int)o->nFilterIndex <= globs.n ? (int)o->nFilterIndex - 1 : 0);
    int r = q.run(o->hwndOwner);
    if (r < 0) return -1;
    if (!r) return FALSE;
    if (globs.n && q.filter >= 0) o->nFilterIndex = q.filter + 1;
    for (int i = 0; i < q.files.n && save; i++) q.files.v[i] = with_ext(q.files.v[i], o->lpstrDefExt);
    WCHAR *one = q.files.v[0];
    remember(one);
    // Una ruta; o carpeta, nombres y un cero de más.
    int len = 0, at = name_at(one), exp = o->Flags & OFN_EXPLORER;
    for (int i = 0; i < q.files.n; i++) len += lstrlenW(q.files.v[i]) + 2;
    WCHAR *all = new WCHAR[len + 4];
    int n = 0;
    if (q.files.n == 1) {
      lstrcpyW(all, one);
      n = lstrlenW(one) + 1 + (multi ? 1 : 0);
    } else {
      int dl = at > 3 ? at - 1 : at;
      memcpy(all, one, dl * sizeof(WCHAR));
      n = dl;
      all[n++] = exp ? 0 : ' ';
      for (int i = 0; i < q.files.n; i++) {
        lstrcpyW(all + n, q.files.v[i] + name_at(q.files.v[i]));
        n += lstrlenW(all + n);
        all[n++] = exp || i == q.files.n - 1 ? 0 : ' ';
      }
      all[n++] = 0;
    }
    h.file = one;
    if (!h.accept(one)) { // el programa lo rechazó (se vuelve a preguntar) o se canceló
      delete[] all;
      if (h.done == 0) return FALSE;
      continue;
    }
    void *buf = ansi ? (void *)((OPENFILENAMEA *)orig)->lpstrFile : (void *)o->lpstrFile;
    int k2 = put_text(buf, o->nMaxFile, all, n, ansi);
    delete[] all;
    if (buf && k2 < 0) {
      if (o->nMaxFile >= 2) { *(WORD *)buf = (WORD)-k2; }
      set_error(FNERR_BUFFERTOOSMALL);
      return FALSE;
    }
    o->nFileOffset = (WORD)(ansi ? WideCharToMultiByte(CP_ACP, 0, one, at, NULL, 0, NULL, NULL) : at);
    int e = q.files.n == 1 ? ext_at(one) : 0;
    o->nFileExtension = (WORD)(e && ansi ? WideCharToMultiByte(CP_ACP, 0, one, e, NULL, 0, NULL, NULL) : e);
    o->Flags &= ~(OFN_READONLY | OFN_EXTENSIONDIFFERENT);
    if (o->lpstrDefExt && e && lstrcmpiW(one + e, o->lpstrDefExt)) o->Flags |= OFN_EXTENSIONDIFFERENT;
    void *title = ansi ? (void *)((OPENFILENAMEA *)orig)->lpstrFileTitle : (void *)o->lpstrFileTitle;
    if (title && o->nMaxFileTitle) put_text(title, o->nMaxFileTitle, one + at, lstrlenW(one + at) + 1, ansi);
    return TRUE;
  }
}

static int filter_len(const char *f) { // textos acabados en cero; el último, en dos
  const char *p = f;
  while (*p) { p += lstrlenA(p) + 1; p += lstrlenA(p) + 1; }
  return (int)(p - f) + 1;
}

typedef BOOL(WINAPI *ofna_t)(OPENFILENAMEA *);
typedef BOOL(WINAPI *ofnw_t)(OPENFILENAMEW *);

// Hasta la 4 la estructura era más corta; con ganchos de Windows 3.1 el diálogo es otro.
static bool ours(DWORD size, DWORD flags, size_t want) {
  return size >= OPENFILENAME_SIZE_VERSION_400W && size <= want &&
         ((flags & OFN_EXPLORER) || !(flags & (OFN_ENABLETEMPLATE | OFN_ENABLETEMPLATEHANDLE)));
}

static BOOL name_w(OPENFILENAMEW *p, bool save) {
  BOOL r = -1;
  if (p && ours(p->lStructSize, p->Flags, sizeof(*p))) r = file_name(p, p, false, save);
  if (r >= 0) return r;
  ofnw_t f = (ofnw_t)COMDLG(save ? C_SAVEW : C_OPENW);
  return f ? f(p) : FALSE;
}
static BOOL name_a(OPENFILENAMEA *p, bool save) {
  BOOL r = -1;
  if (p && ours(p->lStructSize, p->Flags, sizeof(*p))) {
    OPENFILENAMEW w = {};
    memcpy(&w, p, p->lStructSize); // los mismos campos, en el mismo sitio
    WCHAR *t[5] = {from_mb(p->lpstrFilter, p->lpstrFilter ? filter_len(p->lpstrFilter) : 0, CP_ACP), from_mb(p->lpstrFile, -1, CP_ACP),
                   from_mb(p->lpstrInitialDir, -1, CP_ACP), from_mb(p->lpstrTitle, -1, CP_ACP), from_mb(p->lpstrDefExt, -1, CP_ACP)};
    w.lpstrFilter = t[0]; w.lpstrFile = t[1]; w.lpstrInitialDir = t[2]; w.lpstrTitle = t[3]; w.lpstrDefExt = t[4];
    r = file_name(&w, p, true, save);
    if (r > 0) {
      p->nFilterIndex = w.nFilterIndex;
      p->nFileOffset = w.nFileOffset;
      p->nFileExtension = w.nFileExtension;
      p->Flags = w.Flags;
    }
    for (int i = 0; i < 5; i++) delete[] t[i];
  }
  if (r >= 0) return r;
  ofna_t f = (ofna_t)COMDLG(save ? C_SAVEA : C_OPENA);
  return f ? f(p) : FALSE;
}

extern "C" {
BOOL WINAPI GetOpenFileNameA_(OPENFILENAMEA *p) { return name_a(p, false); }
BOOL WINAPI GetOpenFileNameW_(OPENFILENAMEW *p) { return name_w(p, false); }
BOOL WINAPI GetSaveFileNameA_(OPENFILENAMEA *p) { return name_a(p, true); }
BOOL WINAPI GetSaveFileNameW_(OPENFILENAMEW *p) { return name_w(p, true); }
DWORD WINAPI CommDlgExtendedError_(void) {
  DWORD e = (DWORD)(ULONG_PTR)TlsGetValue(tls);
  if (e) return e;
  DWORD(WINAPI *f)(void) = (DWORD(WINAPI *)(void))COMDLG(C_ERROR);
  return f ? f() : 0;
}
}

// ---- IFileOpenDialog / IFileSaveDialog ----
struct Ctl {
  DWORD id;
  int kind; // 0 casilla, 1 lista, 2 texto editable, 3 otro
  WCHAR *label, *text;
  DWORD sel, state;
  List<DWORD> *items;
  Strs *names;
};

class Dialog : public IFileOpenDialog, public IFileSaveDialog, public IFileDialog2, public IFileDialogCustomize, public IOleWindow {
  LONG ref = 1;
  bool save;
  DWORD opts;
  WCHAR *title = NULL, *ok = NULL, *name = NULL, *ext = NULL;
  Strs names, specs;
  UINT type = 1;
  IShellItem *folder = NULL, *deffolder = NULL, *preset = NULL;
  List<IShellItem *> result;
  List<IFileDialogEvents *> sinks;
  List<Ctl *> ctls;
  bool closing = false;
  HRESULT close_hr = S_OK;

  void drop() { for (int i = 0; i < result.n; i++) result.v[i]->Release(); result.n = 0; }
  Ctl *ctl(DWORD id) { for (int i = 0; i < ctls.n; i++) if (ctls.v[i]->id == id) return ctls.v[i]; return NULL; }
  Ctl *make(DWORD id, int kind, LPCWSTR label) {
    if (ctl(id)) return NULL;
    Ctl *c = new Ctl();
    c->id = id; c->kind = kind; c->label = dup(label); c->sel = (DWORD)-1;
    c->state = CDCS_ENABLEDVISIBLE; c->items = new List<DWORD>; c->names = new Strs;
    return ctls.add(c);
  }
  static WCHAR *path_of(IShellItem *i) {
    WCHAR *t = NULL, *r = NULL;
    if (i && SUCCEEDED(i->GetDisplayName(SIGDN_FILESYSPATH, &t))) { r = dup(t); CoTaskMemFree(t); }
    return r;
  }
  static void keep(IShellItem *&d, IShellItem *s) { if (s) s->AddRef(); if (d) d->Release(); d = s; }

public:
  explicit Dialog(bool s) : save(s) {
    opts = s ? FOS_OVERWRITEPROMPT | FOS_NOREADONLYRETURN | FOS_PATHMUSTEXIST | FOS_NOCHANGEDIR
             : FOS_PATHMUSTEXIST | FOS_FILEMUSTEXIST | FOS_NOCHANGEDIR;
  }
  virtual ~Dialog() {
    drop();
    for (int i = 0; i < sinks.n; i++) if (sinks.v[i]) sinks.v[i]->Release();
    for (int i = 0; i < ctls.n; i++) { Ctl *c = ctls.v[i]; delete[] c->label; delete[] c->text; delete c->items; delete c->names; delete c; }
    keep(folder, NULL); keep(deffolder, NULL); keep(preset, NULL);
    delete[] title; delete[] ok; delete[] name; delete[] ext;
  }
  // IUnknown
  STDMETHODIMP QueryInterface(REFIID r, void **o) override {
    if (!o) return E_POINTER;
    *o = NULL;
    if (r == IID_IUnknown || r == IID_IFileDialog || r == IID_IModalWindow || r == IID_IFileDialog2) *o = static_cast<IFileDialog2 *>(this);
    else if (r == IID_IFileOpenDialog && !save) *o = static_cast<IFileOpenDialog *>(this);
    else if (r == IID_IFileSaveDialog && save) *o = static_cast<IFileSaveDialog *>(this);
    else if (r == IID_IFileDialogCustomize) *o = static_cast<IFileDialogCustomize *>(this);
    else if (r == IID_IOleWindow) *o = static_cast<IOleWindow *>(this);
    else return E_NOINTERFACE;
    AddRef();
    return S_OK;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&ref); }
  STDMETHODIMP_(ULONG) Release() override { LONG n = InterlockedDecrement(&ref); if (!n) delete this; return n; }

  // IModalWindow
  STDMETHODIMP Show(HWND owner) override {
    const bool pick = opts & FOS_PICKFOLDERS, multi = !save && (opts & FOS_ALLOWMULTISELECT);
    drop();
    for (;;) {
      Request q;
      closing = false;
      q.put("title", title);
      q.str("accept="); q.label(ok); q.end();
      if (pick) q.flag("folder=1"); else if (save) q.flag("save=1");
      if (multi) q.flag("multi=1");
      WCHAR *pre = path_of(preset), *d = path_of(folder ? folder : deffolder);
      int k = pre ? name_at(pre) : 0;
      if (pre && k) { delete[] d; d = dupn(pre, k); }
      q.dir(d ? d : last_dir);
      delete[] d;
      if (!pick) q.put("name", name && *name ? name : pre ? pre + k : NULL);
      delete[] pre;
      if (!pick) for (int i = 0; i < names.n; i++) q.filter_add(names.v[i], specs.v[i]);
      if (!pick && names.n) q.num("current", type >= 1 && (int)type <= names.n ? (int)type - 1 : 0);
      for (int i = 0, n = 0; i < ctls.n && n < 6; i++) {
        Ctl *c = ctls.v[i];
        if (c->kind > 1 || !(c->state & CDCS_VISIBLE) || !(c->state & CDCS_ENABLED) || (c->kind == 1 && !c->items->n)) continue;
        char t[64];
        n++;
        wsprintfA(t, "choice=%u\x1f", c->id); q.str(t); q.label(c->label);
        if (c->kind == 0) { q.str(c->sel ? "\x1ftrue" : "\x1f" "false"); q.end(); continue; }
        wsprintfA(t, "\x1f%u", c->sel == (DWORD)-1 ? c->items->v[0] : c->sel); q.str(t); q.end();
        for (int j = 0; j < c->items->n; j++) { wsprintfA(t, "opt=%u\x1f", c->items->v[j]); q.str(t); q.label(c->names->v[j]); q.end(); }
      }
      int r = q.run(owner);
      if (r <= 0) return r ? E_FAIL : HRESULT_FROM_WIN32(ERROR_CANCELLED);
      for (int i = 0; i < q.choices.n; i++) {
        char *v = q.choices.v[i], *s = v;
        while (*s && *s != 0x1f) s++;
        Ctl *c = ctl((DWORD)Request::atoi_(v));
        if (!c || !*s) continue;
        DWORD nv = c->kind == 0 ? s[1] == 't' : (DWORD)Request::atoi_(s + 1);
        if (nv == c->sel) continue;
        c->sel = nv;
        for (int j = 0; j < sinks.n; j++) {
          IFileDialogControlEvents *ce;
          if (!sinks.v[j] || FAILED(sinks.v[j]->QueryInterface(IID_IFileDialogControlEvents, (void **)&ce))) continue;
          if (c->kind == 0) ce->OnCheckButtonToggled(this, c->id, nv); else ce->OnItemSelected(this, c->id, nv);
          ce->Release();
        }
      }
      if (!pick && q.filter >= 0 && (UINT)q.filter + 1 != type) {
        type = q.filter + 1;
        for (int j = 0; j < sinks.n; j++) if (sinks.v[j]) sinks.v[j]->OnTypeChange(static_cast<IFileDialog2 *>(this));
      }
      for (int i = 0; i < q.files.n; i++) {
        if (save && !pick) q.files.v[i] = with_ext(q.files.v[i], ext);
        IShellItem *it = item(q.files.v[i]);
        if (it) result.add(it);
      }
      if (!result.n) return E_FAIL;
      remember(q.files.v[0]);
      set(name, q.files.v[0] + name_at(q.files.v[0]));
      IShellItem *up = NULL;
      if (SUCCEEDED(result.v[0]->GetParent(&up))) { keep(folder, up); up->Release(); }
      bool yes = true;
      for (int j = 0; j < sinks.n; j++) if (sinks.v[j]) sinks.v[j]->OnSelectionChange(static_cast<IFileDialog2 *>(this));
      for (int j = 0; j < sinks.n && yes; j++) if (sinks.v[j]) { HRESULT hr = sinks.v[j]->OnFileOk(static_cast<IFileDialog2 *>(this)); yes = hr != S_FALSE && hr != E_ACCESSDENIED; }
      if (closing) return close_hr;
      if (yes) return S_OK;
      drop(); // el programa no lo acepta: se vuelve a preguntar
    }
  }
  // Un archivo que aún no existe también tiene que dar un IShellItem.
  static IShellItem *item(const WCHAR *p) {
    IShellItem *it = NULL;
    if (SUCCEEDED(SHCreateItemFromParsingName(p, NULL, IID_IShellItem, (void **)&it))) return it;
    ITEMIDLIST *l = SHSimpleIDListFromPath(p);
    if (l) { SHCreateItemFromIDList(l, IID_IShellItem, (void **)&it); ILFree(l); }
    return it;
  }

  // IFileDialog
  STDMETHODIMP SetFileTypes(UINT n, const COMDLG_FILTERSPEC *f) override {
    if (names.n) return E_UNEXPECTED;
    for (UINT i = 0; i < n; i++) { names.add(dup(f[i].pszName ? f[i].pszName : L"")); specs.add(dup(f[i].pszSpec ? f[i].pszSpec : L"*")); }
    return S_OK;
  }
  STDMETHODIMP SetFileTypeIndex(UINT i) override { type = i < 1 ? 1 : (int)i > names.n && names.n ? names.n : i; return S_OK; }
  STDMETHODIMP GetFileTypeIndex(UINT *i) override { if (!i) return E_INVALIDARG; *i = names.n ? type : 0; return S_OK; }
  STDMETHODIMP Advise(IFileDialogEvents *e, DWORD *c) override { if (!e || !c) return E_INVALIDARG; e->AddRef(); sinks.add(e); *c = sinks.n; return S_OK; }
  STDMETHODIMP Unadvise(DWORD c) override {
    if (c < 1 || (int)c > sinks.n || !sinks.v[c - 1]) return E_INVALIDARG;
    sinks.v[c - 1]->Release(); sinks.v[c - 1] = NULL;
    return S_OK;
  }
  STDMETHODIMP SetOptions(FILEOPENDIALOGOPTIONS o) override { opts = o; return S_OK; }
  STDMETHODIMP GetOptions(FILEOPENDIALOGOPTIONS *o) override { if (!o) return E_INVALIDARG; *o = opts; return S_OK; }
  STDMETHODIMP SetDefaultFolder(IShellItem *i) override { keep(deffolder, i); return S_OK; }
  STDMETHODIMP SetFolder(IShellItem *i) override { keep(folder, i); return S_OK; }
  STDMETHODIMP GetFolder(IShellItem **i) override {
    if (!i) return E_INVALIDARG;
    *i = folder ? folder : deffolder;
    if (!*i) return SHGetKnownFolderItem(FOLDERID_Documents, KF_FLAG_DEFAULT, NULL, IID_IShellItem, (void **)i);
    (*i)->AddRef();
    return S_OK;
  }
  STDMETHODIMP GetCurrentSelection(IShellItem **i) override { return GetResult(i); }
  STDMETHODIMP SetFileName(LPCWSTR n) override { set(name, n); return S_OK; }
  STDMETHODIMP GetFileName(LPWSTR *n) override { if (!n) return E_INVALIDARG; *n = name ? co_dup(name) : NULL; return name ? S_OK : E_FAIL; }
  STDMETHODIMP SetTitle(LPCWSTR t) override { set(title, t); return S_OK; }
  STDMETHODIMP SetOkButtonLabel(LPCWSTR t) override { set(ok, t); return S_OK; }
  STDMETHODIMP SetFileNameLabel(LPCWSTR) override { return S_OK; }
  STDMETHODIMP GetResult(IShellItem **i) override {
    if (!i) return E_INVALIDARG;
    *i = NULL;
    if (!result.n) return E_UNEXPECTED;
    (*i = result.v[0])->AddRef();
    return S_OK;
  }
  STDMETHODIMP AddPlace(IShellItem *, FDAP) override { return S_OK; }
  STDMETHODIMP SetDefaultExtension(LPCWSTR e) override { set(ext, e); return S_OK; }
  STDMETHODIMP Close(HRESULT hr) override { closing = true; close_hr = hr; return S_OK; }
  STDMETHODIMP SetClientGuid(REFGUID) override { return S_OK; }
  STDMETHODIMP ClearClientData() override { return S_OK; }
  STDMETHODIMP SetFilter(IShellItemFilter *) override { return S_OK; }
  // IFileDialog2
  STDMETHODIMP SetCancelButtonLabel(LPCWSTR) override { return S_OK; }
  STDMETHODIMP SetNavigationRoot(IShellItem *) override { return S_OK; }
  // IFileOpenDialog
  STDMETHODIMP GetResults(IShellItemArray **a) override {
    if (!a) return E_INVALIDARG;
    *a = NULL;
    if (!result.n) return E_UNEXPECTED;
    List<LPCITEMIDLIST> ids;
    for (int i = 0; i < result.n; i++) { LPITEMIDLIST l = NULL; if (SUCCEEDED(SHGetIDListFromObject(result.v[i], &l))) ids.add(l); }
    HRESULT hr = SHCreateShellItemArrayFromIDLists(ids.n, (LPCITEMIDLIST *)ids.v, a);
    for (int i = 0; i < ids.n; i++) ILFree((LPITEMIDLIST)ids.v[i]);
    return hr;
  }
  STDMETHODIMP GetSelectedItems(IShellItemArray **a) override { return GetResults(a); }
  // IFileSaveDialog
  STDMETHODIMP SetSaveAsItem(IShellItem *i) override { keep(preset, i); return S_OK; }
  STDMETHODIMP SetProperties(IPropertyStore *) override { return S_OK; }
  STDMETHODIMP SetCollectedProperties(IPropertyDescriptionList *, WINBOOL) override { return S_OK; }
  STDMETHODIMP GetProperties(IPropertyStore **) override { return E_NOTIMPL; }
  STDMETHODIMP ApplyProperties(IShellItem *, IPropertyStore *, HWND, IFileOperationProgressSink *) override { return S_OK; }
  // IOleWindow
  STDMETHODIMP GetWindow(HWND *w) override { if (w) *w = NULL; return E_FAIL; }
  STDMETHODIMP ContextSensitiveHelp(WINBOOL) override { return E_NOTIMPL; }
  // IFileDialogCustomize
  STDMETHODIMP EnableOpenDropDown(DWORD id) override { return make(id, 1, L"Acción") ? S_OK : E_INVALIDARG; }
  STDMETHODIMP AddMenu(DWORD id, LPCWSTR l) override { return make(id, 3, l) ? S_OK : E_INVALIDARG; }
  STDMETHODIMP AddPushButton(DWORD id, LPCWSTR l) override { return make(id, 3, l) ? S_OK : E_INVALIDARG; }
  STDMETHODIMP AddComboBox(DWORD id) override { return make(id, 1, group) ? S_OK : E_INVALIDARG; }
  STDMETHODIMP AddRadioButtonList(DWORD id) override { return make(id, 1, group) ? S_OK : E_INVALIDARG; }
  STDMETHODIMP AddCheckButton(DWORD id, LPCWSTR l, WINBOOL on) override { Ctl *c = make(id, 0, l); if (c) c->sel = !!on; return c ? S_OK : E_INVALIDARG; }
  STDMETHODIMP AddEditBox(DWORD id, LPCWSTR t) override { Ctl *c = make(id, 2, group); if (c) c->text = dup(t); return c ? S_OK : E_INVALIDARG; }
  STDMETHODIMP AddSeparator(DWORD id) override { return make(id, 3, NULL) ? S_OK : E_INVALIDARG; }
  STDMETHODIMP AddText(DWORD id, LPCWSTR t) override { set(group, t); return make(id, 3, t) ? S_OK : E_INVALIDARG; } // el rótulo del siguiente
  STDMETHODIMP SetControlLabel(DWORD id, LPCWSTR l) override { Ctl *c = ctl(id); if (!c) return E_INVALIDARG; set(c->label, l); return S_OK; }
  STDMETHODIMP GetControlState(DWORD id, CDCONTROLSTATEF *s) override { Ctl *c = ctl(id); if (!c || !s) return E_INVALIDARG; *s = (CDCONTROLSTATEF)c->state; return S_OK; }
  STDMETHODIMP SetControlState(DWORD id, CDCONTROLSTATEF s) override { Ctl *c = ctl(id); if (!c) return E_INVALIDARG; c->state = s; return S_OK; }
  STDMETHODIMP GetEditBoxText(DWORD id, WCHAR **t) override { Ctl *c = ctl(id); if (!c || !t) return E_INVALIDARG; *t = co_dup(c->text); return S_OK; }
  STDMETHODIMP SetEditBoxText(DWORD id, LPCWSTR t) override { Ctl *c = ctl(id); if (!c) return E_INVALIDARG; set(c->text, t); return S_OK; }
  STDMETHODIMP GetCheckButtonState(DWORD id, WINBOOL *b) override { Ctl *c = ctl(id); if (!c || !b) return E_INVALIDARG; *b = c->sel == 1; return S_OK; }
  STDMETHODIMP SetCheckButtonState(DWORD id, WINBOOL b) override { Ctl *c = ctl(id); if (!c) return E_INVALIDARG; c->sel = !!b; return S_OK; }
  STDMETHODIMP AddControlItem(DWORD id, DWORD it, LPCWSTR l) override { Ctl *c = ctl(id); if (!c) return E_INVALIDARG; c->items->add(it); c->names->add(dup(l)); return S_OK; }
  STDMETHODIMP RemoveControlItem(DWORD id, DWORD it) override {
    Ctl *c = ctl(id);
    for (int i = 0; c && i < c->items->n; i++) if (c->items->v[i] == it) {
      delete[] c->names->v[i];
      for (int j = i + 1; j < c->items->n; j++) { c->items->v[j - 1] = c->items->v[j]; c->names->v[j - 1] = c->names->v[j]; }
      c->items->n--; c->names->n--;
      return S_OK;
    }
    return E_INVALIDARG;
  }
  STDMETHODIMP RemoveAllControlItems(DWORD id) override { Ctl *c = ctl(id); if (!c) return E_INVALIDARG; c->items->n = 0; c->names->clear(); return S_OK; }
  STDMETHODIMP GetControlItemState(DWORD, DWORD, CDCONTROLSTATEF *s) override { if (s) *s = CDCS_ENABLEDVISIBLE; return S_OK; }
  STDMETHODIMP SetControlItemState(DWORD, DWORD, CDCONTROLSTATEF) override { return S_OK; }
  STDMETHODIMP GetSelectedControlItem(DWORD id, DWORD *it) override {
    Ctl *c = ctl(id);
    if (!c || !it || c->kind != 1) return E_INVALIDARG;
    *it = c->sel == (DWORD)-1 && c->items->n ? c->items->v[0] : c->sel;
    return S_OK;
  }
  STDMETHODIMP SetSelectedControlItem(DWORD id, DWORD it) override { Ctl *c = ctl(id); if (!c) return E_INVALIDARG; c->sel = it; return S_OK; }
  STDMETHODIMP StartVisualGroup(DWORD id, LPCWSTR l) override { set(group, l); return make(id, 3, l) ? S_OK : E_INVALIDARG; }
  STDMETHODIMP EndVisualGroup() override { set(group, NULL); return S_OK; }
  STDMETHODIMP MakeProminent(DWORD) override { return S_OK; }
  STDMETHODIMP SetControlItemText(DWORD id, DWORD it, LPCWSTR l) override {
    Ctl *c = ctl(id);
    for (int i = 0; c && i < c->items->n; i++) if (c->items->v[i] == it) { set(c->names->v[i], l); return S_OK; }
    return E_INVALIDARG;
  }

private:
  WCHAR *group = NULL;
};

class Factory : public IClassFactory {
  bool save;
public:
  explicit Factory(bool s) : save(s) {}
  virtual ~Factory() {}
  STDMETHODIMP QueryInterface(REFIID r, void **o) override {
    *o = r == IID_IUnknown || r == IID_IClassFactory ? this : NULL;
    return *o ? S_OK : E_NOINTERFACE;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return 2; }
  STDMETHODIMP_(ULONG) Release() override { return 1; }
  STDMETHODIMP CreateInstance(IUnknown *outer, REFIID r, void **o) override {
    if (outer) return CLASS_E_NOAGGREGATION;
    Dialog *d = new Dialog(save);
    HRESULT hr = d->QueryInterface(r, o);
    d->Release();
    return hr;
  }
  STDMETHODIMP LockServer(WINBOOL) override { return S_OK; }
};

extern "C" HRESULT WINAPI DllGetClassObject_(REFCLSID c, REFIID r, void **o) {
  static Factory *open, *save;
  if (!open) { open = new Factory(false); save = new Factory(true); }
  if (c == CLSID_FileOpenDialog) return open->QueryInterface(r, o);
  if (c == CLSID_FileSaveDialog) return save->QueryInterface(r, o);
  HRESULT(WINAPI *f)(REFCLSID, REFIID, void **) = (HRESULT(WINAPI *)(REFCLSID, REFIID, void **))COMDLG(C_CLASS);
  return f ? f(c, r, o) : CLASS_E_CLASSNOTAVAILABLE;
}

// ---- SHBrowseForFolder ----
struct Browse { WCHAR *sel, *ok; };
static LRESULT CALLBACK browse_proc(HWND w, UINT m, WPARAM a, LPARAM l) {
  Browse *b = (Browse *)GetWindowLongPtrW(w, GWLP_USERDATA);
  if (b && (m == BFFM_SETSELECTIONA || m == BFFM_SETSELECTIONW || m == BFFM_SETEXPANDED)) {
    WCHAR p[MAX_PATH] = L"";
    if (!l) return 0;
    if (m != BFFM_SETEXPANDED && a) { // una ruta
      WCHAR *t = m == BFFM_SETSELECTIONA ? from_mb((const char *)l, -1, CP_ACP) : dup((const WCHAR *)l);
      delete[] b->sel;
      b->sel = t;
    } else if (!a && SHGetPathFromIDListW((LPCITEMIDLIST)l, p))
      set(b->sel, p);
    return 0;
  }
  if (b && m == BFFM_SETOKTEXT) { set(b->ok, (const WCHAR *)l); return 0; }
  return DefWindowProcW(w, m, a, l);
}

// `a`: la estructura es de la versión ANSI (solo cambian los textos).
static LPITEMIDLIST browse(BROWSEINFOW *i, bool a, int orig) {
  typedef LPITEMIDLIST(WINAPI * fn)(BROWSEINFOW *);
  int r = -1;
  Browse b = {NULL, NULL};
  LPITEMIDLIST res = NULL;
  if (i && !(i->ulFlags & (BIF_BROWSEFORCOMPUTER | BIF_BROWSEFORPRINTER))) {
    WNDCLASSW c = {};
    c.lpfnWndProc = browse_proc;
    c.hInstance = GetModuleHandleW(NULL);
    c.lpszClassName = L"AuroraBFF";
    RegisterClassW(&c);
    HWND w = i->lpfn ? CreateWindowExW(0, c.lpszClassName, L"", WS_POPUP, 0, 0, 1, 1, i->hwndOwner, NULL, c.hInstance, NULL) : NULL;
    if (w) SetWindowLongPtrW(w, GWLP_USERDATA, (LONG_PTR)&b);
    if (w) i->lpfn(w, BFFM_INITIALIZED, 0, i->lParam);
    for (;;) {
      Request q;
      WCHAR *t = a ? from_mb((const char *)i->lpszTitle, -1, CP_ACP) : dup(i->lpszTitle);
      for (WCHAR *p = t; p && *p; p++) if (*p == '\n' || *p == '\r') *p = ' ';
      q.put("title", t);
      delete[] t;
      if (b.ok) { q.str("accept="); q.label(b.ok); q.end(); }
      q.flag(i->ulFlags & BIF_BROWSEINCLUDEFILES ? "both=1" : "folder=1");
      WCHAR root[MAX_PATH] = L"";
      if (i->pidlRoot) SHGetPathFromIDListW(i->pidlRoot, root);
      q.dir(b.sel && *b.sel ? b.sel : *root ? root : last_dir);
      r = q.run(i->hwndOwner);
      if (r > 0) {
        const WCHAR *f = q.files.v[0];
        res = ILCreateFromPathW(f);
        remember(f);
        if (i->pszDisplayName) put_text(i->pszDisplayName, MAX_PATH, f + name_at(f), lstrlenW(f + name_at(f)) + 1, a);
        i->iImage = 0;
        if (w) i->lpfn(w, BFFM_SELCHANGED, (LPARAM)res, i->lParam);
        // Con BIF_VALIDATE solo se pregunta por nombres tecleados que no existen: aquí no hay.
      }
      break;
    }
    if (w) { SetWindowLongPtrW(w, GWLP_USERDATA, 0); DestroyWindow(w); }
    delete[] b.sel;
    delete[] b.ok;
  }
  if (r >= 0) return res;
  fn f = (fn)original(L"shell32.dll", orig);
  return f ? f(i) : NULL;
}
extern "C" {
LPITEMIDLIST WINAPI SHBrowseForFolderA_(BROWSEINFOA *i) { return browse((BROWSEINFOW *)i, true, S_BROWSEA); }
LPITEMIDLIST WINAPI SHBrowseForFolderW_(BROWSEINFOW *i) { return browse(i, false, S_BROWSEW); }

BOOL WINAPI DllMainCRTStartup(HINSTANCE h, DWORD why, void *) {
  if (why == DLL_PROCESS_ATTACH) {
    tls = TlsAlloc();
    DisableThreadLibraryCalls(h);
  }
  return TRUE;
}
}
