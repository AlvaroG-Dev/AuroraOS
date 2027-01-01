// Programa de Windows de prueba de wine_host.py: abre, guarda y elige carpeta con cada función.
#define UNICODE
#include <initguid.h>
#include <windows.h>
#include <commdlg.h>
#include <dlgs.h>
#include <shlobj.h>
#include <stdio.h>
static int ticks;
static void CALLBACK tick(HWND, UINT, UINT_PTR, DWORD) { ticks++; }
static void out(const WCHAR *s) { char b[2000]; WideCharToMultiByte(CP_UTF8, 0, s, -1, b, 2000, 0, 0); printf("%s", b); }
static char seen[400];
static UINT_PTR CALLBACK hook(HWND h, UINT m, WPARAM, LPARAM l) {
  if (m == WM_INITDIALOG) strcat(seen, "init ");
  if (m == WM_NOTIFY) {
    UINT c = ((NMHDR *)l)->code;
    if (c == CDN_INITDONE) strcat(seen, "done ");
    if (c == CDN_FILEOK) {
      char p[300] = "";
      SendMessageA(GetParent(h), CDM_GETFILEPATH, 300, (LPARAM)p);
      strcat(seen, "ok:"); strcat(seen, p); strcat(seen, " ");
      static int n;
      if (!n++) { SetWindowLongPtrA(h, DWLP_MSGRESULT, 1); return 1; } // a la primera, no
    }
  }
  return 0;
}
static UINT_PTR CALLBACK plantilla(HWND h, UINT m, WPARAM, LPARAM) {
  if (m == WM_INITDIALOG) SetTimer(h, 1, 300, NULL);
  if (m == WM_TIMER && IsWindowVisible(h)) { KillTimer(h, 1); CheckDlgButton(h, 50, 1); sprintf(seen, "casilla=%u", IsDlgButtonChecked(h, 50)); if (!GetDlgItem(h, 50)) strcat(seen, " SIN CONTROL"); PostMessageA(GetParent(h), WM_COMMAND, IDOK, 0); }
  return 0;
}
static int CALLBACK bff(HWND h, UINT m, LPARAM, LPARAM d) { if (m == BFFM_INITIALIZED) SendMessageW(h, BFFM_SETSELECTIONW, TRUE, d); return 0; }
int main(int, char **a) {
  const char *k = a[1];
  SetConsoleOutputCP(CP_UTF8);
  CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
  HWND w = CreateWindowW(L"STATIC", L"wine", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 50, 50, 400, 300, 0, 0, 0, 0);
  for (DWORD t = GetTickCount(); GetTickCount() - t < 700;) { MSG m; while (PeekMessageW(&m, 0, 0, 0, PM_REMOVE)) DispatchMessageW(&m); Sleep(10); }
  SetTimer(NULL, 0, 20, tick);
  if (!strcmp(k, "save")) {
    WCHAR f[400] = L"a.txt", t[100];
    OPENFILENAMEW o = {sizeof(o)};
    o.hwndOwner = w; o.lpstrFile = f; o.nMaxFile = 400; o.lpstrFileTitle = t; o.nMaxFileTitle = 100; o.lpstrTitle = L"Guardar wine";
    o.lpstrFilter = L"Texto (*.txt)\0*.txt; *.md\0Todos\0*.*\0"; o.nFilterIndex = 2; o.lpstrDefExt = L"txt"; o.lpstrInitialDir = L"Z:\\tmp";
    o.Flags = OFN_EXPLORER | OFN_OVERWRITEPROMPT;
    BOOL r = GetSaveFileNameW(&o);
    printf("%d ", r); out(f); printf(" "); out(t); printf(" %lu ", o.nFilterIndex); out(f + o.nFileOffset); printf(" "); out(f + o.nFileExtension); printf(" %d %lu\n", ticks > 3, CommDlgExtendedError());
  } else if (!strcmp(k, "multi")) { // ANSI, con gancho que rechaza una vez
    char f[400] = "", *p = f;
    OPENFILENAMEA o = {sizeof(o)};
    o.hwndOwner = w; o.lpstrFile = f; o.nMaxFile = 400; o.lpstrFilter = "Todos\0*.*\0"; o.lpfnHook = hook;
    o.Flags = OFN_EXPLORER | OFN_ALLOWMULTISELECT | OFN_ENABLEHOOK;
    BOOL r = GetOpenFileNameA(&o);
    printf("%d", r); while (*p) { printf(" [%s]", p); p += strlen(p) + 1; } printf(" %s\n", seen);
  } else if (!strcmp(k, "small")) {
    WCHAR f[4] = L"";
    OPENFILENAMEW o = {sizeof(o)}; o.lpstrFile = f; o.nMaxFile = 4;
    BOOL r = GetOpenFileNameW(&o); printf("%d %lx %d\n", r, CommDlgExtendedError(), f[0]);
  } else if (!strcmp(k, "plantilla")) {
#pragma pack(push, 2)
    struct { DLGTEMPLATE d; WORD z[3]; DLGITEMTEMPLATE i; WORD c[2]; WCHAR t[6]; WORD e; } T = {{WS_CHILD | WS_VISIBLE | DS_3DLOOK, 0, 1, 0, 0, 160, 30}, {0}, {WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 0, 5, 5, 100, 12, 50}, {0xFFFF, 0x80}, L"Capas", 0};
#pragma pack(pop)
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, sizeof(T)); memcpy(GlobalLock(g), &T, sizeof(T)); GlobalUnlock(g);
    WCHAR f[400] = L"";
    OPENFILENAMEW o = {sizeof(o)}; o.hwndOwner = w; o.lpstrFile = f; o.nMaxFile = 400; o.hInstance = (HINSTANCE)g; o.lpfnHook = plantilla; o.lpstrTitle = L"Con plantilla";
    o.Flags = OFN_EXPLORER | OFN_ENABLEHOOK | OFN_ENABLETEMPLATEHANDLE;
    BOOL r = GetOpenFileNameW(&o); printf("%d ", r); out(f); printf(" %s\n", seen);
  } else if (!strcmp(k, "com")) {
    IFileOpenDialog *d; IFileDialogCustomize *c; IShellItemArray *ar; IShellItem *it; WCHAR *p; DWORD n = 0, sel = 0; BOOL on = 0;
    HRESULT h = CoCreateInstance(CLSID_FileOpenDialog, NULL, CLSCTX_INPROC_SERVER, IID_IFileOpenDialog, (void **)&d);
    if (FAILED(h)) return printf("crear %lx\n", h);
    COMDLG_FILTERSPEC s[] = {{L"Imágenes", L"*.png;*.jpg"}, {L"Todo", L"*.*"}};
    d->SetFileTypes(2, s); d->SetTitle(L"Abrir com"); d->SetOkButtonLabel(L"&Importar"); d->SetOptions(FOS_ALLOWMULTISELECT | FOS_FORCEFILESYSTEM);
    d->QueryInterface(IID_IFileDialogCustomize, (void **)&c); c->AddCheckButton(7, L"Solo lectura", FALSE); c->AddComboBox(8); c->AddControlItem(8, 1, L"UTF-8"); c->AddControlItem(8, 2, L"Latin1"); c->SetSelectedControlItem(8, 1);
    h = d->Show(w); printf("%lx", h);
    if (SUCCEEDED(h)) { d->GetResults(&ar); ar->GetCount(&n); for (DWORD i = 0; i < n; i++) { ar->GetItemAt(i, &it); it->GetDisplayName(SIGDN_FILESYSPATH, &p); printf(" "); out(p); } }
    c->GetCheckButtonState(7, &on); c->GetSelectedControlItem(8, &sel); UINT ti; d->GetFileTypeIndex(&ti); printf(" %d %lu %u\n", on, sel, ti);
    c->Release(); d->Release();
  } else {
    WCHAR n[MAX_PATH] = L"", p[MAX_PATH] = L"";
    BROWSEINFOW b = {w, NULL, n, L"Elige carpeta", BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE, bff, (LPARAM)L"Z:\\tmp"};
    LPITEMIDLIST l = SHBrowseForFolderW(&b); if (l) SHGetPathFromIDListW(l, p); printf("%d ", l != NULL); out(p); printf(" "); out(n); printf("\n");
  }
  fflush(stdout);
  return 0;
}
