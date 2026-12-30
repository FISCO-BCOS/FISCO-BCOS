/*
 *  Copyright (C) 2026 FISCO BCOS.
 *  SPDX-License-Identifier: Apache-2.0
 *  Licensed under the Apache License, Version 2.0 (the "License");
 *  you may not use this file except in compliance with the License.
 *  You may obtain a copy of the License at
 *
 *   http://www.apache.org/licenses/LICENSE-2.0
 */

#include <bcos-gateway/libnetwork/Host.h>
#include <bcos-gateway/libnetwork/PeerBlackWhitelist.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include <boost/asio/ssl/verify_context.hpp>
#include <boost/test/unit_test.hpp>
#include <memory>
#include <set>
#include <string>

using namespace bcos::gateway;

namespace bcos::test
{
namespace
{
const std::string kNodeA(128, 'a');  // 64-byte hex node id
const std::string kNodeB(128, 'b');
const std::string kNodeC(128, 'c');
}  // namespace

BOOST_AUTO_TEST_SUITE(PeerBlackWhitelistTest)

BOOST_AUTO_TEST_CASE(whitelistMembershipAndSize)
{
    PeerBlackWhitelist wl(PeerBlackWhitelist::Type::Whitelist,
        std::set<std::string>{kNodeA, kNodeB}, /*enable=*/true);
    BOOST_CHECK(wl.enable());
    BOOST_CHECK_EQUAL(wl.size(), 2U);
    BOOST_CHECK(wl.has(kNodeA));
    BOOST_CHECK(wl.has(kNodeB));
    BOOST_CHECK(!wl.has(kNodeC));
    BOOST_CHECK(!wl.dump().empty());
}

BOOST_AUTO_TEST_CASE(whitelistDisabledMatchesAll)
{
    // A disabled whitelist "has" every peer.
    PeerBlackWhitelist wl(
        PeerBlackWhitelist::Type::Whitelist, std::set<std::string>{kNodeA}, /*enable=*/false);
    BOOST_CHECK(!wl.enable());
    BOOST_CHECK(wl.has(kNodeC));  // disabled → everyone passes
}

BOOST_AUTO_TEST_CASE(whitelistUpdateAndSetEnable)
{
    PeerBlackWhitelist wl(PeerBlackWhitelist::Type::Whitelist, std::set<std::string>{kNodeA}, true);
    wl.update(std::set<std::string>{kNodeB, kNodeC}, true);
    BOOST_CHECK(!wl.has(kNodeA));
    BOOST_CHECK(wl.has(kNodeB));
    BOOST_CHECK_EQUAL(wl.size(), 2U);

    wl.setEnable(false);
    BOOST_CHECK(!wl.enable());
}

BOOST_AUTO_TEST_CASE(blacklistMembership)
{
    PeerBlackWhitelist bl(
        PeerBlackWhitelist::Type::Blacklist, std::set<std::string>{kNodeA}, /*enable=*/true);
    BOOST_CHECK(bl.enable());
    BOOST_CHECK(bl.has(kNodeA));
    BOOST_CHECK(!bl.has(kNodeB));
}

BOOST_AUTO_TEST_CASE(blacklistDisabledMatchesNone)
{
    // A disabled blacklist blocks no one.
    PeerBlackWhitelist bl(
        PeerBlackWhitelist::Type::Blacklist, std::set<std::string>{kNodeA}, /*enable=*/false);
    BOOST_CHECK(!bl.has(kNodeA));  // disabled → nobody is blacklisted
}

BOOST_AUTO_TEST_CASE(hostDefaultListsMatchRemovedNullptrGuards)
{
    // A freshly built Host's default (disabled, empty) lists must behave like the nullptr guards
    // that used to short-circuit the verify callback: blacklist blocks no one, whitelist passes
    // everyone — a swapped Type default here would only surface as rejected live handshakes.
    Host host(nullptr, nullptr, nullptr);
    BOOST_CHECK(!host.peerBlacklist().has(kNodeA));
    BOOST_CHECK(host.peerWhitelist().has(kNodeA));
}

BOOST_AUTO_TEST_CASE(verifyCallbackEnforcesListsOnLeafCertRegardlessOfBasicConstraints)
{
    struct VerifyCallbackTestHost : Host
    {
        using Host::Host;
        using Host::newVerifyCallback;
    };

    auto makeCert = [](bool addCaBasicConstraints) {
        std::unique_ptr<X509, decltype(&X509_free)> cert(X509_new(), &X509_free);
        BOOST_REQUIRE(cert != nullptr);
        X509_set_version(cert.get(), 2);
        auto* name = X509_get_subject_name(cert.get());
        X509_NAME_add_entry_by_txt(
            name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>("peer"), -1, -1, 0);
        X509_set_issuer_name(cert.get(), name);
        if (addCaBasicConstraints)
        {
            std::unique_ptr<BASIC_CONSTRAINTS, decltype(&BASIC_CONSTRAINTS_free)> bc(
                BASIC_CONSTRAINTS_new(), &BASIC_CONSTRAINTS_free);
            BOOST_REQUIRE(bc != nullptr);
            bc->ca = 1;
            BOOST_REQUIRE_EQUAL(X509_add1_ext_i2d(cert.get(), NID_basic_constraints, bc.get(), 1,
                                    X509V3_ADD_DEFAULT),
                1);
        }
        return cert;
    };

    auto invokeVerify = [](std::shared_ptr<VerifyCallbackTestHost> const& host, X509* cert,
                            int depth, std::shared_ptr<std::string> nodeIdOut) {
        std::unique_ptr<X509_STORE_CTX, decltype(&X509_STORE_CTX_free)> storeCtx(
            X509_STORE_CTX_new(), &X509_STORE_CTX_free);
        BOOST_REQUIRE(storeCtx != nullptr);
        BOOST_REQUIRE_EQUAL(X509_STORE_CTX_init(storeCtx.get(), nullptr, cert, nullptr), 1);
        X509_STORE_CTX_set_current_cert(storeCtx.get(), cert);
        X509_STORE_CTX_set_error_depth(storeCtx.get(), depth);
        boost::asio::ssl::verify_context verifyCtx(storeCtx.get());
        auto cb = host->newVerifyCallback(std::move(nodeIdOut));
        return cb(true, verifyCtx);
    };

    auto certNoBc = makeCert(false);
    auto certCaTrue = makeCert(true);

    auto makeHost = [](std::string const& extractedNodeId) {
        auto host = std::make_shared<VerifyCallbackTestHost>(nullptr, nullptr, nullptr);
        host->setEnableSslVerify(true);
        host->setSSLContextPubHandler([extractedNodeId](X509*, std::string& out) {
            out = extractedNodeId;
            return !extractedNodeId.empty();
        });
        host->setSSLContextPubHandlerWithoutExtInfo([extractedNodeId](X509*, std::string& out) {
            out = extractedNodeId;
            return !extractedNodeId.empty();
        });
        return host;
    };

    // Blacklisted leaf cert must be rejected even without BasicConstraints or with CA:TRUE.
    {
        auto host = makeHost(kNodeA);
        host->setPeerBlacklist(
            PeerBlackWhitelist(PeerBlackWhitelist::Type::Blacklist, {kNodeA}, true));
        BOOST_CHECK(!invokeVerify(host, certNoBc.get(), 0, std::make_shared<std::string>()));
        BOOST_CHECK(!invokeVerify(host, certCaTrue.get(), 0, std::make_shared<std::string>()));
        // Issuer certificates at depth > 0 are chain-verified but not checked as peer IDs.
        BOOST_CHECK(invokeVerify(host, certCaTrue.get(), 1, std::make_shared<std::string>()));
    }

    // Enabled whitelist must reject non-member leaf cert regardless of BasicConstraints.
    {
        auto host = makeHost(kNodeA);
        host->setPeerWhitelist(
            PeerBlackWhitelist(PeerBlackWhitelist::Type::Whitelist, {kNodeB}, true));
        BOOST_CHECK(!invokeVerify(host, certNoBc.get(), 0, std::make_shared<std::string>()));
        BOOST_CHECK(!invokeVerify(host, certCaTrue.get(), 0, std::make_shared<std::string>()));
    }

    // Whitelisted leaf cert without BasicConstraints succeeds and populates nodeIdOut.
    {
        auto host = makeHost(kNodeA);
        host->setPeerWhitelist(
            PeerBlackWhitelist(PeerBlackWhitelist::Type::Whitelist, {kNodeA}, true));
        auto out = std::make_shared<std::string>();
        BOOST_CHECK(invokeVerify(host, certNoBc.get(), 0, out));
        BOOST_CHECK(out->starts_with(kNodeA + "#"));
    }

    // Fail-closed when public key extraction fails on leaf cert.
    {
        auto host = makeHost("");
        BOOST_CHECK(!invokeVerify(host, certNoBc.get(), 0, std::make_shared<std::string>()));
    }
}

BOOST_AUTO_TEST_SUITE_END()
}  // namespace bcos::test
