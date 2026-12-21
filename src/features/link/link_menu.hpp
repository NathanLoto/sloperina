#pragma once

#include "app/feature.hpp"

namespace gz::features {

// Inventory, equipment, quest items, songs, dungeon items, masks, and bottles (data_items..).
class InventoryFeature final : public app::Feature {
 public:
  constexpr InventoryFeature() noexcept = default;

  std::string_view name() const noexcept override { return "inventory"; }
  void on_frame(bool menu_open) noexcept override;
  void on_ui_frame(render::UiFrame& ui) noexcept override;
  void on_settings(app::SettingsVisitor& v) noexcept override;
  void on_menu(app::MenuBuilder& root) noexcept override;
  std::span<const app::FeatureVerb> remote_verbs() const noexcept override;
  bool remote_button(std::string_view args, StringSink& out) noexcept;
  bool remote_equip(std::string_view args, StringSink& out) noexcept;
  bool remote_give(std::string_view args, StringSink& out) noexcept;
  bool remote_remove(std::string_view args, StringSink& out) noexcept;
};

extern constinit InventoryFeature g_inventory;
inline InventoryFeature& inventory_feature() noexcept { return g_inventory; }

}  // namespace gz::features
