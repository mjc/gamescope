#pragma once

#include <X11/Xlib-xcb.h>
#include <xcb/composite.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <optional>
#include <vector>

namespace xcb {

  struct ReplyDeleter {
    template <typename T>
    void operator()(T* ptr) const {
      free(const_cast<std::remove_const_t<T>*>(ptr));
    }
  };

  template <typename T>
  using Reply = std::unique_ptr<T, ReplyDeleter>;

  static std::optional<xcb_atom_t> getAtom(xcb_connection_t* connection, std::string_view name) {
    xcb_intern_atom_cookie_t cookie = xcb_intern_atom(connection, false, name.length(), name.data());
    auto reply = Reply<xcb_intern_atom_reply_t>{ xcb_intern_atom_reply(connection, cookie, nullptr) };
    if (!reply) {
      fprintf(stderr, "[Gamescope WSI] Failed to get xcb atom.\n");
      return std::nullopt;
    }
    xcb_atom_t atom = reply->atom;
    return atom;
  }

  template <typename T>
  static std::optional<T> getPropertyValue(xcb_connection_t* connection, xcb_atom_t atom) {
    static_assert(sizeof(T) % 4 == 0);

    xcb_screen_t* screen = xcb_setup_roots_iterator(xcb_get_setup(connection)).data;

    xcb_get_property_cookie_t cookie = xcb_get_property(connection, false, screen->root, atom, XCB_ATOM_CARDINAL, 0, sizeof(T) / sizeof(uint32_t));
    auto reply = Reply<xcb_get_property_reply_t>{ xcb_get_property_reply(connection, cookie, nullptr) };
    if (!reply) {
      fprintf(stderr, "[Gamescope WSI] Failed to read T root window property.\n");
      return std::nullopt;
    }

    if (reply->type != XCB_ATOM_CARDINAL) {
      fprintf(stderr, "[Gamescope WSI] Atom of T was wrong type. Expected XCB_ATOM_CARDINAL.\n");
      return std::nullopt;
    }

    T value = *reinterpret_cast<const T *>(xcb_get_property_value(reply.get()));
    return value;
  }

  template <typename T>
  static std::optional<T> getPropertyValue(xcb_connection_t* connection, std::string_view name) {
    std::optional<xcb_atom_t> atom = getAtom(connection, name);
    if (!atom)
      return std::nullopt;

    return getPropertyValue<T>(connection, *atom);
  }

  template <typename T>
  static std::optional<T> getPropertyValue(xcb_connection_t* connection, xcb_window_t window, std::string_view name) {
    static_assert(sizeof(T) % 4 == 0);

    std::optional<xcb_atom_t> atom = getAtom(connection, name);
    if (!atom)
      return std::nullopt;

    xcb_get_property_cookie_t cookie = xcb_get_property(connection, false, window, *atom, XCB_ATOM_CARDINAL, 0, sizeof(T) / sizeof(uint32_t));
    auto reply = Reply<xcb_get_property_reply_t>{ xcb_get_property_reply(connection, cookie, nullptr) };
    if (!reply) {
      fprintf(stderr, "[Gamescope WSI] getPropertyValue: xcb_get_property failed for window 0x%x.\n", window);
      return std::nullopt;
    }

    // An absent property is expected, eg. on non-Wine windows.
    if (reply->type != XCB_ATOM_CARDINAL || xcb_get_property_value_length(reply.get()) < int(sizeof(T)))
      return std::nullopt;

    T value = *reinterpret_cast<const T *>(xcb_get_property_value(reply.get()));
    return value;
  }

  static std::optional<xcb_window_t> getToplevelWindow(xcb_connection_t* connection, xcb_window_t window) {
    for (;;) {
      xcb_query_tree_cookie_t cookie = xcb_query_tree(connection, window);
      auto reply = Reply<xcb_query_tree_reply_t>{ xcb_query_tree_reply(connection, cookie, nullptr) };

      if (!reply) {
        fprintf(stderr, "[Gamescope WSI] getToplevelWindow: xcb_query_tree failed for window 0x%x.\n", window);
        return std::nullopt;
      }

      if (reply->root == reply->parent)
        return window;

      window = reply->parent;
    }
  }

  // Whether any of these windows is the toplevel or somewhere inside it.
  static bool anyWindowInToplevel(xcb_connection_t* connection, std::vector<xcb_window_t> windows, xcb_window_t toplevel) {
    while (!windows.empty()) {
      if (std::find(windows.begin(), windows.end(), toplevel) != windows.end())
        return true;

      std::vector<xcb_query_tree_cookie_t> cookies;
      for (xcb_window_t window : windows)
        cookies.push_back(xcb_query_tree(connection, window));

      windows.clear();
      for (xcb_query_tree_cookie_t cookie : cookies) {
        auto reply = Reply<xcb_query_tree_reply_t>{ xcb_query_tree_reply(connection, cookie, nullptr) };
        if (reply && reply->parent != XCB_WINDOW_NONE && reply->parent != reply->root)
          windows.push_back(reply->parent);
      }
    }
    return false;
  }

  static std::optional<VkRect2D> getWindowRect(xcb_connection_t* connection, xcb_window_t window) {
    xcb_get_geometry_cookie_t cookie = xcb_get_geometry(connection, window);
    auto reply = Reply<xcb_get_geometry_reply_t>{ xcb_get_geometry_reply(connection, cookie, nullptr) };
    if (!reply) {
      fprintf(stderr, "[Gamescope WSI] getWindowRect: xcb_get_geometry failed for window 0x%x.\n", window);
      return std::nullopt;
    }

    VkRect2D rect = {
      .offset = { reply->x, reply->y },
      .extent = { reply->width, reply->height },
    };

    return rect;
  }

  static VkRect2D clip(VkRect2D parent, VkRect2D child) {
    return VkRect2D {
      .offset = child.offset,
      .extent = VkExtent2D {
        .width  = std::min<uint32_t>(child.extent.width,  std::max<int32_t>(parent.extent.width  - child.offset.x, 0)),
        .height = std::min<uint32_t>(child.extent.height, std::max<int32_t>(parent.extent.height - child.offset.y, 0)),
      },
    };
  }

  static VkExtent2D max(VkExtent2D a, VkExtent2D b) {
    return VkExtent2D {
      .width  = std::max<uint32_t>(a.width,  b.width),
      .height = std::max<uint32_t>(a.height, b.height),
    };
  }

  static VkExtent2D getLargestObscuringChildWindowSize(
      xcb_connection_t* connection,
      const xcb_query_tree_reply_t* treeReply,
      const VkRect2D& ourRect) {
    VkExtent2D largestExtent = {};
    if (!treeReply || treeReply->children_len == 0)
      return largestExtent;

    xcb_window_t* children = xcb_query_tree_children(treeReply);
    const uint32_t count = treeReply->children_len;

    // Pipeline all child attribute queries in a single round-trip.
    std::array<xcb_get_window_attributes_cookie_t, 16> stackAttrCookies;
    std::vector<xcb_get_window_attributes_cookie_t> heapAttrCookies;
    xcb_get_window_attributes_cookie_t* attrCookies = stackAttrCookies.data();
    if (count > stackAttrCookies.size()) {
      heapAttrCookies.resize(count);
      attrCookies = heapAttrCookies.data();
    }

    for (uint32_t i = 0; i < count; i++)
      attrCookies[i] = xcb_get_window_attributes(connection, children[i]);

    // Pipeline geometry queries for obscuring children in a single round-trip.
    std::array<xcb_get_geometry_cookie_t, 16> stackGeomCookies;
    std::vector<xcb_get_geometry_cookie_t> heapGeomCookies;
    uint32_t geomCount = 0;

    for (uint32_t i = 0; i < count; i++) {
      auto attributeReply = Reply<xcb_get_window_attributes_reply_t>{
        xcb_get_window_attributes_reply(connection, attrCookies[i], nullptr)
      };

      const bool obscuring =
        attributeReply &&
        attributeReply->map_state == XCB_MAP_STATE_VIEWABLE &&
        !attributeReply->override_redirect;

      if (obscuring) {
        xcb_get_geometry_cookie_t geomCookie = xcb_get_geometry(connection, children[i]);
        if (geomCount < stackGeomCookies.size() && heapGeomCookies.empty()) {
          stackGeomCookies[geomCount++] = geomCookie;
        } else {
          if (heapGeomCookies.empty())
            heapGeomCookies.assign(stackGeomCookies.begin(), stackGeomCookies.begin() + geomCount);
          heapGeomCookies.push_back(geomCookie);
          geomCount++;
        }
      }
    }

    const xcb_get_geometry_cookie_t* geomCookies = heapGeomCookies.empty()
      ? stackGeomCookies.data()
      : heapGeomCookies.data();

    for (uint32_t i = 0; i < geomCount; i++) {
      auto geomReply = Reply<xcb_get_geometry_reply_t>{
        xcb_get_geometry_reply(connection, geomCookies[i], nullptr)
      };
      if (geomReply) {
        VkRect2D childRect = {
          .offset = { geomReply->x, geomReply->y },
          .extent = { geomReply->width, geomReply->height },
        };
        VkRect2D clippedRect = clip(ourRect, childRect);
        largestExtent = max(largestExtent, clippedRect.extent);
      }
    }

    return largestExtent;
  }

}

inline int32_t iabs(int32_t a) {
  if (a < 0)
    return -a;

  return a;
}
