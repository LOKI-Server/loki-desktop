#pragma once
class wxWindow;
class wxPanel;
namespace loki {
class Store;
wxPanel* build_vault_page(wxWindow* parent, Store& store);
void activate_vault_page(wxPanel* page);
}
