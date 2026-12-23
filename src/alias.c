#include "alias.h"
#include "workspace.h"
#include "misc/helpers.h"
#include <CoreFoundation/CFBase.h>
#include <CoreFoundation/CoreFoundation.h>

struct menu_item {
  char* owner;
  char* name;

  float x_pos;
  uint32_t wid;
  uint64_t layer;

  CGRect bounds;
  AXUIElementRef element;
};

void menu_item_init(struct menu_item* menu_item) {
  memset(menu_item, 0, sizeof(struct menu_item)); 
  menu_item->x_pos = g_nirvana.x;
}

void menu_item_clear(struct menu_item* menu_item) {
  if (menu_item->name) free(menu_item->name);
  if (menu_item->owner) free(menu_item->owner);
  if (menu_item->element) CFRelease(menu_item->element);
  memset(menu_item, 0, sizeof(struct menu_item)); 
}

struct menu_item_list {
  struct menu_item* menu_items;
  uint32_t menu_item_count;
};

void menu_item_list_init(struct menu_item_list* menu_item_list, uint32_t menu_item_count) {
  menu_item_list->menu_items = malloc(sizeof(struct menu_item)*menu_item_count);
  menu_item_list->menu_item_count = menu_item_count;
  for (int i = 0; i < menu_item_count; i++) {
    menu_item_init(menu_item_list->menu_items + i);
  }
}

void menu_item_list_sort(struct menu_item_list* menu_item_list) {
  struct menu_item tmp;
  for (int i = 0; i < menu_item_list->menu_item_count; i++) {
    float highest_value = g_nirvana.x;
    uint32_t highest_value_index = 0;
    for (int j = i; j < menu_item_list->menu_item_count; j++) {
      if (menu_item_list->menu_items[j].x_pos > highest_value) {
        highest_value = menu_item_list->menu_items[j].x_pos;
        highest_value_index = j;
      }
    }
    if (i != highest_value_index) {
      tmp = menu_item_list->menu_items[i];
      menu_item_list->menu_items[i]
                            = menu_item_list->menu_items[highest_value_index];
      menu_item_list->menu_items[highest_value_index] = tmp;
    }
  }
}

void menu_item_list_clear(struct menu_item_list* menu_item_list) {
  if (menu_item_list->menu_items) {
    for (int i = 0; i < menu_item_list->menu_item_count; i++) {
      menu_item_clear(menu_item_list->menu_items + i);
    }
    free(menu_item_list->menu_items);
  }
  memset(menu_item_list, 0, sizeof(struct menu_item_list)); 
}

static CFTypeRef ax_copy(AXUIElementRef element, CFStringRef attribute, CFTypeID type) {
  CFTypeRef value = NULL;
  AXUIElementCopyAttributeValue(element, attribute, &value);
  if (value && CFGetTypeID(value) != type) {
    CFRelease(value);
    value = NULL;
  }
  return value;
}

static bool ax_frame(AXUIElementRef element, CGRect* frame) {
  AXValueRef origin = ax_copy(element, kAXPositionAttribute, AXValueGetTypeID());
  AXValueRef size = ax_copy(element, kAXSizeAttribute, AXValueGetTypeID());
  bool success = origin && size
                 && AXValueGetValue(origin, kAXValueTypeCGPoint, &frame->origin)
                 && AXValueGetValue(size, kAXValueTypeCGSize, &frame->size)
                 && frame->size.width >= 1 && frame->size.height >= 1;

  if (origin) CFRelease(origin);
  if (size) CFRelease(size);
  return success;
}

// The wrappers around an item belong to the agent, the first element that does
// not is the item of the application owning it. The items of the agent itself
// are the innermost element. While the screen is locked the tree is cyclic.
static AXUIElementRef ax_copy_item(AXUIElementRef child, pid_t agent, pid_t* owner) {
  *owner = agent;
  AXUIElementRef element = CFRetain(child);
  for (int depth = 0; depth < 8; depth++) {
    if (AXUIElementGetPid(element, owner) != kAXErrorSuccess
        || *owner != agent                                  ) break;

    CFArrayRef nested = ax_copy(element,
                                kAXChildrenAttribute,
                                CFArrayGetTypeID()   );

    bool leaf = !nested || CFArrayGetCount(nested) == 0;
    if (!leaf) {
      CFRelease(element);
      element = CFRetain(CFArrayGetValueAtIndex(nested, 0));
    }
    if (nested) CFRelease(nested);
    if (leaf) break;
  }
  return element;
}

// macOS 27: The menu bar is a single window drawn by the MenuBarAgent. The
// items in it are only exposed as accessibility children of that window, each
// wrapping an element of the application owning the item.
static struct menu_item_list menu_bar_agent_items(pid_t pid) {
  struct menu_item_list menu_item_list = { 0 };

  static bool prompted = false;
  if (!AXIsProcessTrusted()) {
    if (!prompted) {
      CFDictionaryRef options = CFDictionaryCreate(NULL,
                                  (const void**)&kAXTrustedCheckOptionPrompt,
                                  (const void**)&kCFBooleanTrue,
                                  1,
                                  &kCFTypeDictionaryKeyCallBacks,
                                  &kCFTypeDictionaryValueCallBacks           );
      AXIsProcessTrustedWithOptions(options);
      CFRelease(options);
      prompted = true;
    }
    return menu_item_list;
  }

  // A busy agent must not be able to stall the bar
  AXUIElementRef system = AXUIElementCreateSystemWide();
  AXUIElementSetMessagingTimeout(system, 0.25f);
  CFRelease(system);

  AXUIElementRef agent = AXUIElementCreateApplication(pid);
  CFArrayRef windows = ax_copy(agent, kAXWindowsAttribute, CFArrayGetTypeID());
  for (int i = 0; windows && i < CFArrayGetCount(windows); i++) {
    AXUIElementRef window = CFArrayGetValueAtIndex(windows, i);
    uint32_t wid = 0;
    if (_AXUIElementGetWindow(window, &wid) != kAXErrorSuccess) continue;

    CFArrayRef children = ax_copy(window,
                                  kAXChildrenAttribute,
                                  CFArrayGetTypeID()   );

    int child_count = children ? CFArrayGetCount(children) : 0;
    menu_item_list.menu_items = realloc(menu_item_list.menu_items,
                                        sizeof(struct menu_item)
                                        * (menu_item_list.menu_item_count
                                           + child_count                 ));

    for (int j = 0; j < child_count; j++) {
      AXUIElementRef child = CFArrayGetValueAtIndex(children, j);
      CGRect frame;
      if (!ax_frame(child, &frame)) continue;

      pid_t owner;
      AXUIElementRef element = ax_copy_item(child, pid, &owner);

      // Only the agent is asked for an identifier, any other application
      // would have to be woken up for it and could stall the bar.
      CFStringRef name_ref = owner == pid ? ax_copy(element,
                                                    kAXIdentifierAttribute,
                                                    CFStringGetTypeID()    )
                                          : NULL;

      char* name = name_ref ? cfstring_copy(name_ref) : NULL;
      char* owner_name = workspace_copy_app_name_for_pid(owner);

      struct menu_item* menu_item = menu_item_list.menu_items
                                    + menu_item_list.menu_item_count++;

      menu_item_init(menu_item);
      menu_item->owner = owner_name ? owner_name : string_copy(MENUBAR_AGENT);
      menu_item->name = name ? name : string_copy("");
      menu_item->x_pos = frame.origin.x;
      menu_item->wid = wid;
      menu_item->bounds = frame;
      menu_item->element = CFRetain(child);

      if (name_ref) CFRelease(name_ref);
      CFRelease(element);
    }
    if (children) CFRelease(children);
  }

  if (windows) CFRelease(windows);
  CFRelease(agent);
  menu_item_list_sort(&menu_item_list);

  // Most applications give their items no identifier, those are numbered per
  // application from right to left instead (back to front, such that the
  // items in front of the current one are still unnamed).
  for (int i = (int)menu_item_list.menu_item_count - 1; i >= 0; i--) {
    struct menu_item* item = menu_item_list.menu_items + i;
    if (*item->name) continue;

    int index = 0;
    for (int j = 0; j < i; j++) {
      struct menu_item* other = menu_item_list.menu_items + j;
      if (!*other->name && strcmp(other->owner, item->owner) == 0) index++;
    }

    free(item->name);
    item->name = malloc(32);
    snprintf(item->name, 32, "Item-%d", index);
  }

  return menu_item_list;
}

struct menu_item_list get_menu_item_list() {
  pid_t agent_pid = workspace_pid_for_bundle_id(MENUBAR_AGENT);
  if (agent_pid) return menu_bar_agent_items(agent_pid);

  CFArrayRef window_list = CGWindowListCopyWindowInfo(kCGWindowListOptionAll,
                                                      kCGNullWindowID        );
  int window_count = CFArrayGetCount(window_list);

  struct menu_item_list menu_item_list;
  menu_item_list_init(&menu_item_list, window_count);

  int item_count = 0;
  for (int i = 0; i < window_count; ++i) {
    CFDictionaryRef dictionary = CFArrayGetValueAtIndex(window_list, i);
    if (!dictionary) continue;

    CFStringRef owner_ref = CFDictionaryGetValue(dictionary,
                                                 kCGWindowOwnerName);

    CFNumberRef owner_pid_ref = CFDictionaryGetValue(dictionary,
                                                     kCGWindowOwnerPID);

    CFStringRef name_ref = CFDictionaryGetValue(dictionary, kCGWindowName);
    CFNumberRef layer_ref = CFDictionaryGetValue(dictionary, kCGWindowLayer);
    CFDictionaryRef bounds_ref = CFDictionaryGetValue(dictionary,
                                                      kCGWindowBounds);
    CFNumberRef window_id_ref = CFDictionaryGetValue(dictionary,
                                                     kCGWindowNumber);


    if (!name_ref || !owner_ref || !owner_pid_ref || !layer_ref || !bounds_ref
        || !window_id_ref)
      continue;

    long long int layer = 0;
    CFNumberGetValue(layer_ref, CFNumberGetType(layer_ref), &layer);
    uint64_t owner_pid = 0;
    CFNumberGetValue(owner_pid_ref,
                     CFNumberGetType(owner_pid_ref),
                     &owner_pid                     );

    if (layer != MENUBAR_LAYER) continue;
    CGRect bounds = CGRectNull;
    if (!CGRectMakeWithDictionaryRepresentation(bounds_ref, &bounds)) continue;
    char* owner_copy = cfstring_copy(owner_ref);
    if (string_equals(owner_copy, "Window Server")) {
      free(owner_copy);
      continue;
    }

    uint64_t wid;
    CFNumberGetValue(window_id_ref,
                     CFNumberGetType(window_id_ref),
                     &wid                           );
    
    struct menu_item* menu_item = menu_item_list.menu_items + item_count++;
    menu_item->owner = owner_copy;
    menu_item->name = cfstring_copy(name_ref);
    menu_item->x_pos = bounds.origin.x;
    menu_item->wid = wid;
    menu_item->layer = layer;
    menu_item->bounds = bounds;
  }

  menu_item_list.menu_item_count = item_count;
  menu_item_list_sort(&menu_item_list);
  CFRelease(window_list);
  return menu_item_list;
}

void print_all_menu_items(FILE* rsp) {
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 110000
  if (__builtin_available(macOS 11.0, *)) {
    if (!CGRequestScreenCaptureAccess()) {
      respond(rsp, "[!] Query (default_menu_items): Screen Recording "
                   "Permissions not given. Restart SketchyBar after granting "
                   "permissions.\n");
      return;
    }
  }

#endif
  struct menu_item_list menu_item_list = get_menu_item_list();
  if (menu_item_list.menu_item_count > 0) {
    fprintf(rsp, "[\n");
    int counter = 0;
    for (int i = 0; i < menu_item_list.menu_item_count; i++) {
      struct menu_item* item = menu_item_list.menu_items + i;
      if (counter++ > 0) {
        fprintf(rsp, ", \n");
      }
      char* escaped_owner = escape_string(item->owner);
      char* escaped_name = escape_string(item->name);
      fprintf(rsp, "\t\"%s,%s(%d)\"", escaped_owner ? escaped_owner : "(null)",
                                      escaped_name ? escaped_name : "(null)",
                                      counter     );
      free(escaped_owner);
      free(escaped_name);
    }
    fprintf(rsp, "\n]\n");
  } else if (!AXIsProcessTrusted()) {
    respond(rsp, "[!] Query (default_menu_items): No menu items found. On "
                 "macOS 27 and later these are only available with "
                 "Accessibility Permissions.\n");
  }
  menu_item_list_clear(&menu_item_list);
}

void alias_get_permission(struct alias* alias) { 
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 110000 
  if (__builtin_available(macOS 11.0, *)) {
    alias->permission = CGRequestScreenCaptureAccess();
  }
#else
  if(__builtin_available(macos 10.15, *)) {
    CGImageRef img = CGWindowListCreateImage(CGRectMake(0, 0, 1, 1),
                                             kCGWindowListOptionOnScreenOnly,
                                             kCGNullWindowID,
                                             kCGWindowImageDefault           );

    CFRelease(img);
  }
#endif
}

void alias_init(struct alias* alias) {
  alias->name = NULL;
  alias->owner = NULL;
  alias->color_override = false;
  color_init(&alias->color, 0xffff0000);
  alias->update_frequency = 1;
  alias->counter = 0;
  alias->element = NULL;

  window_init(&alias->window);
  image_init(&alias->image);
}

static void alias_find_window(struct alias* alias) {
  if (alias->element) CFRelease(alias->element);
  alias->element = NULL;

  struct menu_item_list menu_item_list = get_menu_item_list();
  
  for (int i = 0; i < menu_item_list.menu_item_count; ++i) {
    struct menu_item* item = menu_item_list.menu_items + i;
    if (!alias->owner || strcmp(alias->owner, item->owner) != 0) continue;
    if (!alias->name || strcmp(alias->name, item->name) != 0) {
      if (alias->name) {
        char indexed_name[strlen(alias->name) + 32];
        snprintf(indexed_name, strlen(alias->name) + 32,
                               "%s(%d)",
                               item->name,
                               i + 1                    );
        if (strcmp(alias->name, indexed_name) != 0) continue; 
      } else if (strcmp(item->name, "") != 0) continue;
    }

    alias->window.id = item->wid;
    alias->window.frame.size = item->bounds.size;
    alias->window.origin = item->bounds.origin;
    if (item->element) alias->element = CFRetain(item->element);

    menu_item_list_clear(&menu_item_list);
    return;
  }
  alias->window.id = 0;
  menu_item_list_clear(&menu_item_list);
}

static bool alias_update_image(struct alias* alias, bool forced) {
  if (alias->window.id == 0) alias_find_window(alias);
  if (alias->window.id == 0) return false;

  // macOS 27: The item is a region of the menu bar window and moves within it
  CGRect region = CGRectNull;
  if (alias->element && !ax_frame(alias->element, &region)) {
    alias_find_window(alias);
    if (!alias->element || !ax_frame(alias->element, &region)) {
      // The item is gone, redraw once such that its last image does not stay
      bool had_image = alias->image.image_ref;
      alias->window.id = 0;
      image_destroy(&alias->image);
      return had_image;
    }
  }
  if (alias->element) region = CGRectIntegral(region);

  bool disabled = false;
  CGImageRef image_ref = window_capture(&alias->window, region, &disabled);

  if (!image_ref) {
    if (!disabled) {
      alias->window.id = 0;
      image_destroy(&alias->image);
    }
    return false;
  }

  return image_set_image(&alias->image,
                         image_ref,
                         alias->window.frame,
                         forced              );
}

void alias_setup(struct alias* alias, char* owner, char* name) {
  alias->name = name;
  alias->owner = owner;
  alias_get_permission(alias);
  alias_update_image(alias, true);
}

uint32_t alias_get_length(struct alias* alias) {
  if (alias->image.image_ref) return alias->image.bounds.size.width;
  return 0;
}

uint32_t alias_get_height(struct alias* alias) {
  if (alias->image.image_ref) return alias->image.bounds.size.height;
  return 0;
}

bool alias_update(struct alias* alias, bool forced) {
  if (alias->update_frequency == 0) return false;

  alias->counter++;
  if (forced || alias->counter >= alias->update_frequency) {
    alias->counter = 0;
    if (alias_update_image(alias, forced)) {
      return true;
    }
  }
  return false;
}

// macOS 27: Opens the menu of the item the alias shows
void alias_click(struct alias* alias) {
  pid_t agent, owner;
  if (!alias->element
      || AXUIElementGetPid(alias->element, &agent) != kAXErrorSuccess) return;

  AXUIElementRef item = ax_copy_item(alias->element, agent, &owner);
  AXUIElementPerformAction(item, kAXPressAction);
  CFRelease(item);
}

void alias_draw(struct alias* alias, CGContextRef context) {
  if (!alias->image.image_ref) return;

  if (alias->color_override) {
    CGContextSaveGState(context);
    image_draw(&alias->image, context);
    CGContextClipToMask(context, alias->image.bounds, alias->image.image_ref);
    CGContextSetRGBFillColor(context,
                             alias->color.r,
                             alias->color.g,
                             alias->color.b,
                             alias->color.a );

    CGContextFillRect(context, alias->image.bounds);
    CGContextRestoreGState(context);
  }
  else {
    image_draw(&alias->image, context);
  }
}

void alias_destroy(struct alias* alias) {
  image_destroy(&alias->image);
  if (alias->element) CFRelease(alias->element);
  if (alias->name) free(alias->name);
  if (alias->owner) free(alias->owner);
  alias->name = NULL;
  alias->owner = NULL;
}

void alias_calculate_bounds(struct alias* alias, uint32_t x, uint32_t y) {
  image_calculate_bounds(&alias->image, x, y);
}

bool alias_parse_sub_domain(struct alias* alias, FILE* rsp, struct token property, char* message) {
  struct key_value_pair key_value_pair = get_key_value_pair(property.text,'.');
  if (key_value_pair.key && key_value_pair.value) {
    struct token subdom = { key_value_pair.key, strlen(key_value_pair.key) };
    struct token entry = { key_value_pair.value, strlen(key_value_pair.value)};
    if (token_equals(subdom, SUB_DOMAIN_SHADOW))
      return shadow_parse_sub_domain(&alias->image.shadow,
                                     rsp,
                                     entry,
                                     message              );
    else if (token_equals(subdom, SUB_DOMAIN_COLOR)) {
      bool changed = !alias->color_override;
      alias->color_override = true;
      return color_parse_sub_domain(&alias->color, rsp, entry, message)
            || changed;
    }
    else {
      respond(rsp, "[!] Alias: Invalid subdomain '%s'\n", subdom.text);
    }
  }
  else if (token_equals(property, PROPERTY_COLOR)) {
    color_set_hex(&alias->color, token_to_uint32t(get_token(&message)));
    alias->color_override = true;
    return true;
  } else if (token_equals(property, PROPERTY_SCALE)) {
    return image_set_scale(&alias->image, token_to_float(get_token(&message)));
  } else if (token_equals(property, PROPERTY_UPDATE_FREQ)) {
    alias->update_frequency = token_to_uint32t(get_token(&message));
    return false;
  } else {
    respond(rsp, "[!] Alias: Invalid property '%s' \n", property.text);
  }
  return false;
}
