#pragma once
#include "core/domain/repository_error.hpp"
#include "features/auth/domain/auth_repository.hpp"
#include "features/account/domain/account_repository.hpp"
#include "features/auth/infrastructure/foghub_cookie_storage.hpp"
#include "features/providers/infrastructure/foghub_transport.hpp"
#include "features/providers/infrastructure/foghub_html.hpp"
#include <nlohmann/json.hpp>
#include <atomic>
#include <chrono>
#include <memory>
#include <map>
#include <functional>

namespace fog::foghub {
class GamerApiError final : public RepositoryError {
public:
    GamerApiError(long status, nlohmann::json details);
    long status() const noexcept { return status_; }
    const nlohmann::json& details() const noexcept { return details_; }
private:
    long status_;
    nlohmann::json details_;
};

// One serialized worker owns the session, its repositories and saved sign-in.
class Session {
public:
    using Diagnostic = std::function<void(const std::string&)>;
    Session(WebTransport& transport, CookieStore& storage, Diagnostic diagnostic = {});
    AuthData auth() const { return auth_; }
    bool authenticated() const noexcept { return authenticated_.load(); }
    void validateLogin(const LoginRequest&) const;
    AuthResult login(const LoginRequest&);
    AuthResult answer(const AuthAnswer&);
    RestoreAuthResult restore();
    void forget();
    std::string storageError() const { return storageError_; }
    UserProfile profile();
    std::vector<HistoryEntry> history();
    std::string readPublic(const std::string& path);
    bool usesGamerApi() const noexcept { return transport_.usesGamerApi(); }
    nlohmann::json gamerApi(const std::string& path, const std::optional<nlohmann::json>& body = std::nullopt);
    std::vector<nlohmann::json> gamerSessions(bool activeOnly = false);
    void cancel() noexcept { transport_.cancel(); }
private:
    friend class Catalog;
    friend class Rentals;
    // Raw page evidence stays private to infrastructure. Rental commands use
    // the same complete/account-verified history reader as the read adapter.
    struct OwnHistory {
        AuthData owner;
        std::optional<Money> balance;
        std::vector<HistoryRow> rows;
        std::vector<std::string> pages;
        std::map<std::string,std::size_t> rowPages;
    };
    OwnHistory ownHistory();
    std::string readRentalPage(const std::string& path);
    WebResponse submitPairing(const std::string& computer, const Query& fields, bool freshPair = false);
    WebResponse closeRental(const std::string& rental);
    WebResponse submitSessionRating(const std::string& rental,const Query& fields);
    WebResponse get(const std::string& path, bool requiresAuth);
    UserProfile verifiedProfile();
    nlohmann::json requestGamer(const std::string& path, const std::optional<nlohmann::json>& body,
        const std::string& token);
    AuthResult acceptGamerLogin(const nlohmann::json& data);
    UserProfile verifiedGamerProfile();
    void clearChallenge() noexcept;
    void invalidate(bool removeSaved);
    void persist();
    void accept(const UserProfile& profile);
    void balanceDiagnostic(const std::string&) const noexcept;
    WebTransport& transport_;
    CookieStore& storage_;
    AuthData auth_{{ProviderId::FogHub,{}}, AuthState::SignedOut, 0};
    std::atomic_bool authenticated_{false};
    std::string storageError_;
    std::string bearerToken_;
    std::string gamerUserId_;
    std::string twoFactorToken_;
    std::chrono::steady_clock::time_point twoFactorExpires_{};
    int twoFactorAttempts_ = 0;
    Diagnostic diagnostic_;
};

class Auth final : public AuthRepository {
public:
    explicit Auth(Session& session) : session_(session) {}
    AuthData auth() const override { return session_.auth(); }
    bool authenticated() const noexcept override { return session_.authenticated(); }
    AuthCapabilities capabilities() const noexcept override { return {LoginMethod::Credentials}; }
    void validateLogin(const LoginRequest& request) const override { session_.validateLogin(request); }
    AuthResult begin(const LoginRequest& request) override { return session_.login(request); }
    AuthResult answer(const AuthAnswer& answer) override { return session_.answer(answer); }
    RestoreAuthResult restore() override { return session_.restore(); }
    void forget() override { session_.forget(); }
    std::string storageError() const override { return session_.storageError(); }
private:
    Session& session_;
};
class Account final : public AccountRepository {
public:
    explicit Account(Session& session) : session_(session) {}
    UserProfile profile() override { return session_.profile(); }
    std::vector<HistoryEntry> history() override { return session_.history(); }
private:
    Session& session_;
};
class Catalog final : public CatalogRepository {
public:
    explicit Catalog(Session& session) : session_(session) {}
    Page<Game> games(const GameQuery&) override;
    Game game(const EntityId&) override;
    Page<Computer> computers(const ComputerQuery&) override;
    std::optional<Computer> computer(const EntityId&) override;
    AutomaticComputers recommend(const ComputerQuery&) override;
    std::vector<Computer> playStationComputers(const CatalogProgress& = {}, const CatalogCancellation& = {}) override;
    void cancel() noexcept override { session_.cancel(); }
private:
    Session& session_;
};

// Isolated, unauthenticated Gamer API catalog.
std::shared_ptr<CatalogRepository> makePublicCatalog(Session::Diagnostic diagnostic = {});

// Owns the read adapters; composition attaches rental and streaming separately.
class ReadRepositories {
public:
    explicit ReadRepositories(const std::string& cookiePath);
    AuthRepository& auth() { return auth_; }
    AccountRepository& account() { return account_; }
    CatalogRepository& catalog() { return catalog_; }
    std::shared_ptr<CatalogRepository> publicCatalog();
    void cancel() noexcept { session_.cancel(); }
private:
    std::unique_ptr<WebTransport> transport_;
    std::unique_ptr<CookieStore> storage_;
    Session session_;
    Auth auth_;
    Account account_;
    Catalog catalog_;
};
}
