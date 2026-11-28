// Native UI Automation backend (Windows SDK only, UIAutomationClient.h).  Each tool call makes its own UIA client on its own
// COM apartment.  Tree reads use a cache request (one cross-process call per child instead of one per property).  Every
// cross-process call is bounded by the client's transaction timeout (kTransactionMs), and walks stop at a time budget, so a
// hung application cannot hang Max for long.  Acting re-finds the element by runtime id and checks name, type and id again.
#include <windows.h>
#include <objbase.h>  // the COM `interface` macro used by UIAutomationClient.h

#include <UIAutomationClient.h>
#include <wrl/client.h>

#include <chrono>
#include <cmath>
#include <set>
#include <string>
#include <vector>

#include "desktop/hosted.hpp"
#include "desktop/ui_automation.hpp"

namespace max::desktop {

using Microsoft::WRL::ComPtr;

namespace {

constexpr DWORD kTransactionMs = 2000;
constexpr int kUiaMaxDepth = 30;  // same cap as the logic's kMaxDepth

std::string narrow(const wchar_t* w, size_t n) {
  if (!w || n == 0) return {};
  const int m = WideCharToMultiByte(CP_UTF8, 0, w, static_cast<int>(n), nullptr, 0, nullptr, nullptr);
  if (m <= 0) return {};
  std::string out(static_cast<size_t>(m), '\0');
  WideCharToMultiByte(CP_UTF8, 0, w, static_cast<int>(n), out.data(), m, nullptr, nullptr);
  return out;
}

HWND to_hwnd(int64_t v) { return reinterpret_cast<HWND>(static_cast<intptr_t>(v)); }

/// Per-thread COM apartment for one tool call (tool handlers run on arbitrary worker threads).
struct ComInit {
  bool owned = false;
  ComInit() { owned = SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)); }
  ~ComInit() {
    if (owned) CoUninitialize();
  }
  ComInit(const ComInit&) = delete;
  ComInit& operator=(const ComInit&) = delete;
};

/// Per-monitor DPI awareness for one call, so UIA rectangles and SetCursorPos use the same physical pixels.
struct DpiScope {
  DPI_AWARENESS_CONTEXT old = nullptr;
  DpiScope() { old = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2); }
  ~DpiScope() {
    if (old) SetThreadDpiAwarenessContext(old);
  }
  DpiScope(const DpiScope&) = delete;
  DpiScope& operator=(const DpiScope&) = delete;
};

struct VariantGuard {
  VARIANT v;
  VariantGuard() { VariantInit(&v); }
  ~VariantGuard() { VariantClear(&v); }
  VariantGuard(const VariantGuard&) = delete;
  VariantGuard& operator=(const VariantGuard&) = delete;
};

constexpr PROPERTYID kCachedProps[] = {
    UIA_ControlTypePropertyId,
    UIA_NamePropertyId,
    UIA_AutomationIdPropertyId,
    UIA_ClassNamePropertyId,
    UIA_IsEnabledPropertyId,
    UIA_IsOffscreenPropertyId,
    UIA_IsPasswordPropertyId,
    UIA_HasKeyboardFocusPropertyId,
    UIA_BoundingRectanglePropertyId,
    UIA_RuntimeIdPropertyId,
    UIA_IsInvokePatternAvailablePropertyId,
    UIA_IsTogglePatternAvailablePropertyId,
    UIA_IsSelectionItemPatternAvailablePropertyId,
    UIA_IsExpandCollapsePatternAvailablePropertyId,
    UIA_IsValuePatternAvailablePropertyId,
    UIA_IsLegacyIAccessiblePatternAvailablePropertyId,
};

/// One UIA client: COM apartment, IUIAutomation with timeouts, control-view walker, and the cache request.
class Uia {
 public:
  Uia() {
    if (FAILED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&uia_))) || !uia_)
      throw OsError("UI Automation is not available");
    ComPtr<IUIAutomation2> u2;
    if (SUCCEEDED(uia_.As(&u2)) && u2) {
      u2->put_ConnectionTimeout(kTransactionMs);
      u2->put_TransactionTimeout(kTransactionMs);
    }
    if (FAILED(uia_->get_ControlViewWalker(walker_.GetAddressOf())) || !walker_) throw OsError("UI Automation has no control view");
    if (FAILED(uia_->CreateCacheRequest(cache_.GetAddressOf())) || !cache_) throw OsError("UI Automation cache request failed");
    for (PROPERTYID id : kCachedProps) cache_->AddProperty(id);
  }
  IUIAutomation* uia() const { return uia_.Get(); }
  IUIAutomationTreeWalker* walker() const { return walker_.Get(); }
  IUIAutomationCacheRequest* cache() const { return cache_.Get(); }

 private:
  ComInit com_;  // first member: destroyed last, after every COM pointer below is released
  ComPtr<IUIAutomation> uia_;
  ComPtr<IUIAutomationTreeWalker> walker_;
  ComPtr<IUIAutomationCacheRequest> cache_;
};

std::string control_name(int id) {
  switch (id) {
    case UIA_ButtonControlTypeId: return "Button";
    case UIA_CalendarControlTypeId: return "Calendar";
    case UIA_CheckBoxControlTypeId: return "CheckBox";
    case UIA_ComboBoxControlTypeId: return "ComboBox";
    case UIA_EditControlTypeId: return "Edit";
    case UIA_HyperlinkControlTypeId: return "Hyperlink";
    case UIA_ImageControlTypeId: return "Image";
    case UIA_ListItemControlTypeId: return "ListItem";
    case UIA_ListControlTypeId: return "List";
    case UIA_MenuControlTypeId: return "Menu";
    case UIA_MenuBarControlTypeId: return "MenuBar";
    case UIA_MenuItemControlTypeId: return "MenuItem";
    case UIA_ProgressBarControlTypeId: return "ProgressBar";
    case UIA_RadioButtonControlTypeId: return "RadioButton";
    case UIA_ScrollBarControlTypeId: return "ScrollBar";
    case UIA_SliderControlTypeId: return "Slider";
    case UIA_SpinnerControlTypeId: return "Spinner";
    case UIA_StatusBarControlTypeId: return "StatusBar";
    case UIA_TabControlTypeId: return "Tab";
    case UIA_TabItemControlTypeId: return "TabItem";
    case UIA_TextControlTypeId: return "Text";
    case UIA_ToolBarControlTypeId: return "ToolBar";
    case UIA_ToolTipControlTypeId: return "ToolTip";
    case UIA_TreeControlTypeId: return "Tree";
    case UIA_TreeItemControlTypeId: return "TreeItem";
    case UIA_CustomControlTypeId: return "Custom";
    case UIA_GroupControlTypeId: return "Group";
    case UIA_ThumbControlTypeId: return "Thumb";
    case UIA_DataGridControlTypeId: return "DataGrid";
    case UIA_DataItemControlTypeId: return "DataItem";
    case UIA_DocumentControlTypeId: return "Document";
    case UIA_SplitButtonControlTypeId: return "SplitButton";
    case UIA_WindowControlTypeId: return "Window";
    case UIA_PaneControlTypeId: return "Pane";
    case UIA_HeaderControlTypeId: return "Header";
    case UIA_HeaderItemControlTypeId: return "HeaderItem";
    case UIA_TableControlTypeId: return "Table";
    case UIA_TitleBarControlTypeId: return "TitleBar";
    case UIA_SeparatorControlTypeId: return "Separator";
    case UIA_SemanticZoomControlTypeId: return "SemanticZoom";
    case UIA_AppBarControlTypeId: return "AppBar";
    default: return "Unknown";
  }
}

std::string cached_string(IUIAutomationElement* el, PROPERTYID id) {
  VariantGuard g;
  if (FAILED(el->GetCachedPropertyValue(id, &g.v)) || g.v.vt != VT_BSTR || !g.v.bstrVal) return {};
  return narrow(g.v.bstrVal, SysStringLen(g.v.bstrVal));
}

bool cached_bool(IUIAutomationElement* el, PROPERTYID id, bool def) {
  VariantGuard g;
  if (FAILED(el->GetCachedPropertyValue(id, &g.v)) || g.v.vt != VT_BOOL) return def;
  return g.v.boolVal != VARIANT_FALSE;
}

int cached_i4(IUIAutomationElement* el, PROPERTYID id, int def) {
  VariantGuard g;
  if (FAILED(el->GetCachedPropertyValue(id, &g.v)) || g.v.vt != VT_I4) return def;
  return g.v.lVal;
}

std::string safearray_ints(SAFEARRAY* sa) {
  LONG lo = 0, hi = -1;
  if (FAILED(SafeArrayGetLBound(sa, 1, &lo)) || FAILED(SafeArrayGetUBound(sa, 1, &hi)) || hi < lo) return {};
  int* data = nullptr;
  if (FAILED(SafeArrayAccessData(sa, reinterpret_cast<void**>(&data))) || !data) return {};
  std::string out;
  for (LONG i = lo; i <= hi; ++i) {
    if (i > lo) out += '.';
    out += std::to_string(data[i - lo]);
  }
  SafeArrayUnaccessData(sa);
  return out;
}

std::string cached_runtime_id(IUIAutomationElement* el) {
  VariantGuard g;
  if (FAILED(el->GetCachedPropertyValue(UIA_RuntimeIdPropertyId, &g.v)) || g.v.vt != (VT_ARRAY | VT_I4) || !g.v.parray) return {};
  return safearray_ints(g.v.parray);
}

UiRect cached_rect(IUIAutomationElement* el) {
  UiRect r;
  VariantGuard g;
  if (FAILED(el->GetCachedPropertyValue(UIA_BoundingRectanglePropertyId, &g.v)) || g.v.vt != (VT_ARRAY | VT_R8) || !g.v.parray)
    return r;
  LONG lo = 0, hi = -1;
  if (FAILED(SafeArrayGetLBound(g.v.parray, 1, &lo)) || FAILED(SafeArrayGetUBound(g.v.parray, 1, &hi)) || hi - lo + 1 != 4) return r;
  double* d = nullptr;
  if (FAILED(SafeArrayAccessData(g.v.parray, reinterpret_cast<void**>(&d))) || !d) return r;
  // left, top, width, height
  r.left = static_cast<int>(std::lround(d[0]));
  r.top = static_cast<int>(std::lround(d[1]));
  r.right = static_cast<int>(std::lround(d[0] + d[2]));
  r.bottom = static_cast<int>(std::lround(d[1] + d[3]));
  SafeArrayUnaccessData(g.v.parray);
  return r;
}

/// The element's identity and state from the cache, plus the value / toggle state where that is cheap and meaningful.
UiRaw read_node(IUIAutomationElement* el, int parent, int depth) {
  UiRaw r;
  r.parent = parent;
  r.depth = depth;
  r.control_type = control_name(cached_i4(el, UIA_ControlTypePropertyId, 0));
  r.name = cached_string(el, UIA_NamePropertyId);
  r.automation_id = cached_string(el, UIA_AutomationIdPropertyId);
  r.class_name = cached_string(el, UIA_ClassNamePropertyId);
  r.enabled = cached_bool(el, UIA_IsEnabledPropertyId, true);
  r.offscreen = cached_bool(el, UIA_IsOffscreenPropertyId, false);
  r.password = cached_bool(el, UIA_IsPasswordPropertyId, false);
  r.focused = cached_bool(el, UIA_HasKeyboardFocusPropertyId, false);
  r.runtime_id = cached_runtime_id(el);
  r.bounds = cached_rect(el);
  if (cached_bool(el, UIA_IsInvokePatternAvailablePropertyId, false)) r.patterns |= kPatInvoke;
  if (cached_bool(el, UIA_IsTogglePatternAvailablePropertyId, false)) r.patterns |= kPatToggle;
  if (cached_bool(el, UIA_IsSelectionItemPatternAvailablePropertyId, false)) r.patterns |= kPatSelect;
  if (cached_bool(el, UIA_IsExpandCollapsePatternAvailablePropertyId, false)) r.patterns |= kPatExpand;
  if (cached_bool(el, UIA_IsValuePatternAvailablePropertyId, false)) r.patterns |= kPatValue;
  if (cached_bool(el, UIA_IsLegacyIAccessiblePatternAvailablePropertyId, false)) r.patterns |= kPatLegacy;

  if ((r.patterns & kPatValue) && !r.password &&
      (r.control_type == "Edit" || r.control_type == "Document" || r.control_type == "ComboBox")) {
    ComPtr<IUIAutomationValuePattern> vp;
    if (SUCCEEDED(el->GetCurrentPatternAs(UIA_ValuePatternId, IID_PPV_ARGS(&vp))) && vp) {
      BSTR b = nullptr;
      if (SUCCEEDED(vp->get_CurrentValue(&b))) {
        r.has_value = true;
        r.value = narrow(b, SysStringLen(b));
      }
      SysFreeString(b);
    }
  }
  if ((r.patterns & kPatToggle) && (r.control_type == "CheckBox" || r.control_type == "RadioButton")) {
    ComPtr<IUIAutomationTogglePattern> tp;
    if (SUCCEEDED(el->GetCurrentPatternAs(UIA_TogglePatternId, IID_PPV_ARGS(&tp))) && tp) {
      ToggleState st = ToggleState_Off;
      if (SUCCEEDED(tp->get_CurrentToggleState(&st))) {
        r.toggle_state = st == ToggleState_On ? "On" : st == ToggleState_Indeterminate ? "Indeterminate" : "Off";
      }
    }
  }
  return r;
}

struct WalkLimits {
  int max_depth = 12;
  int max_nodes = 1500;
  std::chrono::steady_clock::time_point deadline;
};

/// Runtime ids already read in this snapshot: a UWP content tree can be reached from the frame and from its CoreWindow.
using Seen = std::set<std::string>;

/// Depth-first read of the control view below `el` (which is already read into `out`'s parent slot by the caller).
void walk(const Uia& u, IUIAutomationElement* el, int parent, int depth, const WalkLimits& lim, UiSnapshot& out, Seen& seen) {
  const std::string rid = cached_runtime_id(el);
  if (!rid.empty() && !seen.insert(rid).second) return;
  out.nodes.push_back(read_node(el, parent, depth));
  const int me = static_cast<int>(out.nodes.size()) - 1;
  ComPtr<IUIAutomationElement> child;
  if (FAILED(u.walker()->GetFirstChildElementBuildCache(el, u.cache(), child.GetAddressOf()))) {
    out.backend_truncated = true;
    return;
  }
  if (!child) return;
  if (depth >= lim.max_depth) {
    out.backend_truncated = true;
    return;
  }
  while (child) {
    if (static_cast<int>(out.nodes.size()) >= lim.max_nodes || std::chrono::steady_clock::now() > lim.deadline) {
      out.backend_truncated = true;
      return;
    }
    walk(u, child.Get(), me, depth + 1, lim, out, seen);
    ComPtr<IUIAutomationElement> next;
    if (FAILED(u.walker()->GetNextSiblingElementBuildCache(child.Get(), u.cache(), next.GetAddressOf()))) {
      out.backend_truncated = true;
      return;
    }
    child = next;
  }
}

/// Finds the element with this runtime id below `el` (same bounds as the snapshot), or nullptr.
ComPtr<IUIAutomationElement> find_by_runtime_id(const Uia& u, IUIAutomationElement* el, const std::string& rid, int depth,
                                                int& budget, std::chrono::steady_clock::time_point deadline) {
  if (budget-- <= 0 || std::chrono::steady_clock::now() > deadline) return nullptr;
  if (cached_runtime_id(el) == rid) return ComPtr<IUIAutomationElement>(el);
  if (depth >= kUiaMaxDepth) return nullptr;
  ComPtr<IUIAutomationElement> child;
  if (FAILED(u.walker()->GetFirstChildElementBuildCache(el, u.cache(), child.GetAddressOf()))) return nullptr;
  while (child) {
    if (auto hit = find_by_runtime_id(u, child.Get(), rid, depth + 1, budget, deadline)) return hit;
    ComPtr<IUIAutomationElement> next;
    if (FAILED(u.walker()->GetNextSiblingElementBuildCache(child.Get(), u.cache(), next.GetAddressOf()))) return nullptr;
    child = next;
  }
  return nullptr;
}

UiOpResult result_of(HRESULT hr, const char* what) {
  UiOpResult r;
  if (SUCCEEDED(hr)) {
    r.status = UiOpStatus::Done;
  } else {
    r.status = UiOpStatus::Failed;
    r.detail = std::string(what) + " failed (code " + std::to_string(static_cast<unsigned long>(hr)) + ")";
  }
  return r;
}

UiOpResult failed(std::string why) {
  UiOpResult r;
  r.status = UiOpStatus::Failed;
  r.detail = std::move(why);
  return r;
}

UiOpResult click_centre(IUIAutomationElement* el, int64_t hwnd) {
  DpiScope dpi;
  el->SetFocus();  // best effort: the click below is what matters
  RECT rc{};
  if (FAILED(el->get_CurrentBoundingRectangle(&rc)) || rc.right <= rc.left || rc.bottom <= rc.top)
    return failed("the control has no visible area");
  const HWND h = to_hwnd(hwnd);
  if (GetForegroundWindow() != h) {
    SetForegroundWindow(h);
    Sleep(120);
  }
  if (GetForegroundWindow() != h) return failed("its window is not in front; nothing was clicked");
  SetCursorPos((rc.left + rc.right) / 2, (rc.top + rc.bottom) / 2);
  INPUT in[2] = {};
  in[0].type = INPUT_MOUSE;
  in[0].mi.dwFlags = MOUSEEVENTF_LEFTDOWN;
  in[1].type = INPUT_MOUSE;
  in[1].mi.dwFlags = MOUSEEVENTF_LEFTUP;
  if (SendInput(2, in, sizeof(INPUT)) != 2) return failed("Windows refused the click");
  UiOpResult r;
  r.status = UiOpStatus::Done;
  return r;
}

class Win32Ui final : public UiBackend {
 public:
  UiSnapshot snapshot(int64_t hwnd, int max_depth, int max_nodes, int timeout_ms) override {
    Uia u;
    ComPtr<IUIAutomationElement> root;
    if (FAILED(u.uia()->ElementFromHandleBuildCache(to_hwnd(hwnd), u.cache(), root.GetAddressOf())) || !root)
      throw OsError("the window exposes no accessibility tree");
    WalkLimits lim;
    lim.max_depth = max_depth;
    lim.max_nodes = max_nodes;
    lim.deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    UiSnapshot out;
    Seen seen;
    walk(u, root.Get(), -1, 0, lim, out, seen);
    // UWP apps: the content is in CoreWindow children; read each one below the frame's root (node 0)
    for (HWND core : hosted::core_windows(to_hwnd(hwnd))) {
      if (static_cast<int>(out.nodes.size()) >= lim.max_nodes || std::chrono::steady_clock::now() > lim.deadline) {
        out.backend_truncated = true;
        break;
      }
      ComPtr<IUIAutomationElement> content;
      if (FAILED(u.uia()->ElementFromHandleBuildCache(core, u.cache(), content.GetAddressOf())) || !content) continue;
      walk(u, content.Get(), 0, 1, lim, out, seen);
    }
    return out;
  }

  UiOpResult act(const UiTarget& t, UiOp op, const std::string& text) override {
    try {
      Uia u;
      ComPtr<IUIAutomationElement> root;
      if (FAILED(u.uia()->ElementFromHandleBuildCache(to_hwnd(t.hwnd), u.cache(), root.GetAddressOf())) || !root)
        return failed("the window is gone");
      int budget = kReadNodesBudget;
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2500);
      ComPtr<IUIAutomationElement> el = find_by_runtime_id(u, root.Get(), t.runtime_id, 0, budget, deadline);
      for (HWND core : hosted::core_windows(to_hwnd(t.hwnd))) {  // UWP content lives in the CoreWindow child
        if (el) break;
        ComPtr<IUIAutomationElement> content;
        if (FAILED(u.uia()->ElementFromHandleBuildCache(core, u.cache(), content.GetAddressOf())) || !content) continue;
        el = find_by_runtime_id(u, content.Get(), t.runtime_id, 1, budget, deadline);
      }
      if (!el) return failed("the element is gone; call desktop_ui_tree again");
      if (cached_string(el.Get(), UIA_NamePropertyId) != t.name || control_name(cached_i4(el.Get(), UIA_ControlTypePropertyId, 0)) != t.control_type ||
          cached_string(el.Get(), UIA_AutomationIdPropertyId) != t.automation_id)
        return failed("the element changed since it was read; call desktop_ui_tree again");
      if (cached_bool(el.Get(), UIA_IsPasswordPropertyId, false)) return failed("password field");
      return perform(el.Get(), t, op, text);
    } catch (const std::exception&) {
      return failed("UI Automation did not answer");
    }
  }

  std::optional<UiFocus> focused() override {
    try {
      Uia u;
      ComPtr<IUIAutomationElement> el;
      if (FAILED(u.uia()->GetFocusedElementBuildCache(u.cache(), el.GetAddressOf())) || !el) return std::nullopt;
      UIA_HWND nh = nullptr;
      HWND top = nullptr;
      if (SUCCEEDED(el->get_CurrentNativeWindowHandle(&nh)) && nh) top = GetAncestor(static_cast<HWND>(nh), GA_ROOT);
      if (!top) top = GetForegroundWindow();
      if (!top) return std::nullopt;
      UiFocus f;
      f.hwnd = static_cast<int64_t>(reinterpret_cast<intptr_t>(top));
      f.runtime_id = cached_runtime_id(el.Get());
      return f;
    } catch (const std::exception&) {
      return std::nullopt;
    }
  }

  std::string text_of(int64_t hwnd) override {
    try {
      Uia u;
      ComPtr<IUIAutomationElement> root;
      if (FAILED(u.uia()->ElementFromHandle(to_hwnd(hwnd), root.GetAddressOf())) || !root) return {};
      VariantGuard v;
      v.v.vt = VT_BOOL;
      v.v.boolVal = VARIANT_TRUE;
      ComPtr<IUIAutomationCondition> has_text;
      if (FAILED(u.uia()->CreatePropertyCondition(UIA_IsTextPatternAvailablePropertyId, v.v, has_text.GetAddressOf()))) return {};
      ComPtr<IUIAutomationElement> el;
      if (FAILED(root->FindFirst(TreeScope_Descendants, has_text.Get(), el.GetAddressOf())) || !el) return {};
      ComPtr<IUIAutomationTextPattern> tp;
      if (FAILED(el->GetCurrentPatternAs(UIA_TextPatternId, IID_PPV_ARGS(&tp))) || !tp) return {};
      ComPtr<IUIAutomationTextRange> range;
      if (FAILED(tp->get_DocumentRange(range.GetAddressOf())) || !range) return {};
      BSTR b = nullptr;
      std::string out;
      if (SUCCEEDED(range->GetText(60000, &b))) out = narrow(b, SysStringLen(b));
      SysFreeString(b);
      return out;
    } catch (const std::exception&) {
      return {};
    }
  }

  bool is_own_window(int64_t hwnd) override {
    const HWND h = to_hwnd(hwnd);
    if (!h) return true;  // no window: refuse
    if (h == GetConsoleWindow()) return true;
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    return pid == GetCurrentProcessId();
  }

 private:
  static constexpr int kReadNodesBudget = 1500;

  static UiOpResult perform(IUIAutomationElement* el, const UiTarget& t, UiOp op, const std::string& text) {
    switch (op) {
      case UiOp::Invoke: {
        ComPtr<IUIAutomationInvokePattern> p;
        if (FAILED(el->GetCurrentPatternAs(UIA_InvokePatternId, IID_PPV_ARGS(&p))) || !p) return UiOpResult{};
        return result_of(p->Invoke(), "Invoke");
      }
      case UiOp::Toggle: {
        ComPtr<IUIAutomationTogglePattern> p;
        if (FAILED(el->GetCurrentPatternAs(UIA_TogglePatternId, IID_PPV_ARGS(&p))) || !p) return UiOpResult{};
        return result_of(p->Toggle(), "Toggle");
      }
      case UiOp::Select: {
        ComPtr<IUIAutomationSelectionItemPattern> p;
        if (FAILED(el->GetCurrentPatternAs(UIA_SelectionItemPatternId, IID_PPV_ARGS(&p))) || !p) return UiOpResult{};
        return result_of(p->Select(), "Select");
      }
      case UiOp::Expand: {
        ComPtr<IUIAutomationExpandCollapsePattern> p;
        if (FAILED(el->GetCurrentPatternAs(UIA_ExpandCollapsePatternId, IID_PPV_ARGS(&p))) || !p) return UiOpResult{};
        ExpandCollapseState st = ExpandCollapseState_Collapsed;
        if (FAILED(p->get_CurrentExpandCollapseState(&st))) return failed("could not read the expanded state");
        if (st == ExpandCollapseState_Collapsed) return result_of(p->Expand(), "Expand");
        UiOpResult r;
        r.status = UiOpStatus::Done;
        r.detail = "already expanded";
        return r;
      }
      case UiOp::LegacyDefault: {
        ComPtr<IUIAutomationLegacyIAccessiblePattern> p;
        if (FAILED(el->GetCurrentPatternAs(UIA_LegacyIAccessiblePatternId, IID_PPV_ARGS(&p))) || !p) return UiOpResult{};
        return result_of(p->DoDefaultAction(), "DoDefaultAction");
      }
      case UiOp::SetValue: {
        ComPtr<IUIAutomationValuePattern> p;
        if (FAILED(el->GetCurrentPatternAs(UIA_ValuePatternId, IID_PPV_ARGS(&p))) || !p) return UiOpResult{};
        BOOL ro = FALSE;
        if (SUCCEEDED(p->get_CurrentIsReadOnly(&ro)) && ro) return failed("the field is read-only");
        const std::wstring w = [&] {
          if (text.empty()) return std::wstring();
          const int n = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
          std::wstring out(static_cast<size_t>(n), L'\0');
          MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), n);
          return out;
        }();
        BSTR b = SysAllocStringLen(w.data(), static_cast<UINT>(w.size()));
        const HRESULT hr = p->SetValue(b);
        SysFreeString(b);
        return result_of(hr, "SetValue");
      }
      case UiOp::ReadValue: {
        ComPtr<IUIAutomationValuePattern> p;
        if (FAILED(el->GetCurrentPatternAs(UIA_ValuePatternId, IID_PPV_ARGS(&p))) || !p) return UiOpResult{};
        BSTR b = nullptr;
        const HRESULT hr = p->get_CurrentValue(&b);
        UiOpResult r = result_of(hr, "read the value");
        if (SUCCEEDED(hr)) r.value = narrow(b, SysStringLen(b));
        SysFreeString(b);
        return r;
      }
      case UiOp::Focus:
        return result_of(el->SetFocus(), "SetFocus");
      case UiOp::ClickCenter:
        return click_centre(el, t.hwnd);
    }
    return UiOpResult{};
  }
};

}  // namespace

std::shared_ptr<UiBackend> make_win32_ui_backend() { return std::make_shared<Win32Ui>(); }

}  // namespace max::desktop
