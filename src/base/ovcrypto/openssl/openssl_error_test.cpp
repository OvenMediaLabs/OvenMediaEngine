//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Hyunjun Jang
//  Copyright (c) 2026 OvenMediaLabs. All rights reserved.
//
//==============================================================================
#include <gtest/gtest.h>
#include <openssl/err.h>
#include <openssl/ssl.h>

#include "./openssl_error.h"

TEST(OpensslError, SslErrorUsesQueuedSslEntry)
{
	SSL_CTX *ctx = ::SSL_CTX_new(::TLS_method());
	ASSERT_NE(ctx, nullptr);
	SSL *ssl = ::SSL_new(ctx);
	ASSERT_NE(ssl, nullptr);

	::ERR_clear_error();
	ERR_raise(ERR_LIB_SSL, SSL_R_EE_KEY_TOO_SMALL);

	ov::OpensslError error(ssl, -1);

	EXPECT_EQ(error.GetCode(), SSL_ERROR_SSL);
	EXPECT_TRUE(error.GetMessage().IndexOf("ee key too small") >= 0) << error.GetMessage().CStr();

	::SSL_free(ssl);
	::SSL_CTX_free(ctx);
}
