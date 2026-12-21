// Onglet « Perso » du menu F2 : changer la tenue de mon personnage.
//
// Ce qui est possible avec les natives documentées par VISE (et seulement
// elles) :
//   - prendre la tenue d'un passant proche (on lit sa tenue comme on lit la
//     mienne pour la partager, outfit.cpp) ;
//   - prendre la même tenue qu'un autre joueur (celle déjà mise sur sa copie) ;
//   - revenir à la tenue d'avant (jusqu'à kUndoDepth fois) ;
//   - 3 tenues favorites, enregistrées dans nonovi-perso.ini à côté du plugin ;
//   - se nettoyer (boue, eau, sang, sueur), seulement dans mon jeu.
//
// Ce qui n'est PAS possible : parcourir tout le catalogue de vêtements du jeu.
// Aucune native documentée ne liste les vêtements ; la doc VISE ne décrit cette
// liste que par lecture directe de la mémoire du jeu, ce que les règles du
// projet excluent.
//
// La tenue se met avec la recette déjà utilisée pour les copies (outfit.cpp,
// doc VISE luau-cookbook « Dressing a Ped From an Outfit Collection ») :
// collection remplie, chargée, puis appliquée. Ensuite Sync::outfit_changed()
// renvoie ma tenue tout de suite : l'autre joueur la voit dès qu'elle est
// chargée chez lui.
#pragma once

#include "game.hpp"

#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace nonovi {

class Sync;

// Ce que l'onglet Perso affiche (copié à chaque tick, lu par le menu).
struct PersoView {
    std::string status;            // dernier résultat (« tenue mise », erreur…)
    bool busy = false;             // une tenue est en cours de chargement
    int undo = 0;                  // tenues d'avant disponibles
    bool favorite[3] = {false, false, false};
};

// Demande faite depuis le menu (thread de la fenêtre), exécutée au tick.
struct PersoRequest {
    enum class Kind { None, Passerby, Player, Undo, WearFavorite, SaveFavorite, Clean } kind = Kind::None;
    int32_t arg = -1; // joueur ou numéro de favori (0 à 2)
};

class Wardrobe {
public:
    using Logger = std::function<void(const std::string&)>;
    static constexpr int kFavorites = 3;

    // Lit nonovi-perso.ini (fichier seulement, aucune native).
    Wardrobe(Game& game, std::filesystem::path dir, Logger log);

    // Depuis le tick. sync peut être nul (jeu en solo).
    void request(const PersoRequest& r, Sync* sync);
    void tick(double now_s, Sync* sync);
    [[nodiscard]] PersoView view() const;

private:
    // Commence à mettre cette tenue sur mon personnage.
    void wear(std::vector<uint64_t> items, const std::string& what, bool remember);
    void finish(bool ok, const std::string& status);
    [[nodiscard]] NativeHandle pick_passerby(NativeHandle me);
    void save_favorites() const;
    void set_status(const std::string& s);

    Game& game_;
    std::filesystem::path file_;
    Logger log_;
    double now_s_ = 0;

    // Chargement en cours.
    int32_t coll_ = -1;
    NativeHandle req_{};
    bool req_ready_ = false;
    double since_s_ = 0;
    std::string what_;
    std::vector<uint64_t> before_;  // tenue portée avant ce changement
    bool remember_ = false;         // la garder pour « revenir à la tenue d'avant »
    bool changed_ = false;          // tenue mise : à renvoyer aux autres

    std::deque<std::vector<uint64_t>> undo_;
    std::vector<uint64_t> favorites_[kFavorites];
    std::deque<NativeHandle> tried_; // passants déjà essayés (les plus récents)
    std::string status_;
};

} // namespace nonovi
