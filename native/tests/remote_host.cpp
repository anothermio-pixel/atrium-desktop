#include "shell/remote_host.h"
#include "shell/rustdesk_session.h"

#include <gtest/gtest.h>

using atrium::RemoteEvidence;
using atrium::RemoteHostInSession;
using atrium::RemoteHostKind;
using atrium::RemoteSessionLatch;

TEST(RemoteHost, UuToolMustBeHiddenAndVersioned)
{
    EXPECT_TRUE(atrium::UuSessionTool(L"Qt51514QWindowToolSaveBits", false));
    EXPECT_FALSE(atrium::UuSessionTool(L"Qt51514QWindowToolSaveBits", true));
    EXPECT_FALSE(atrium::UuSessionTool(L"QtQWindowToolSaveBits", false));
    EXPECT_FALSE(atrium::UuSessionTool(L"Qt51514QWindowIcon", false));
}

TEST(RemoteHost, ManualAndOverlappingSessions)
{
    RemoteSessionLatch latch;
    EXPECT_TRUE(latch.Visible(true, false));
    EXPECT_FALSE(latch.Visible(false, false));
    latch.Update(RemoteEvidence::Strong);
    EXPECT_TRUE(latch.Visible(false, false));
    latch.Update(RemoteEvidence::None);
    latch.Update(RemoteEvidence::None);
    EXPECT_TRUE(latch.Visible(false, true));
    EXPECT_TRUE(latch.Visible(true, false));
    EXPECT_FALSE(latch.Visible(false, false));
}

TEST(RemoteHost, RustDeskRequiresSessionCountAndHandlesReconnect)
{
    EXPECT_FALSE(atrium::RustDeskSessionTip(L"other.exe", L"RustDesk - 123\n1"));
    EXPECT_FALSE(atrium::RustDeskSessionTip(L"RustDesk.exe", L"RustDesk - 123\n0"));
    EXPECT_TRUE(atrium::RustDeskSessionTip(L"C:\\tools\\RustDesk.exe", L"RustDesk - 123\n1"));
    atrium::RustDeskSession session;
    EXPECT_TRUE(session.Update(true, true, 100));
    EXPECT_TRUE(session.Update(true, false, 500));
    EXPECT_TRUE(session.Update(true, true, 800));
    EXPECT_TRUE(session.Update(true, false, 900));
    EXPECT_FALSE(session.Update(true, false, 5900));
}

// Measured on UU Remote 2026-12-11: idle 1 UDP endpoint and 1 server link;
// connected 7 to 158 UDP endpoints and 3 to 8 links.
TEST(RemoteHost, UuIdleIsNoSession)
{
    EXPECT_EQ(RemoteHostInSession(RemoteHostKind::UU, {1, 1}), RemoteEvidence::None);
    EXPECT_EQ(RemoteHostInSession(RemoteHostKind::UU, {1, 2}), RemoteEvidence::None); // a server link reconnecting
}

TEST(RemoteHost, UuMediaIsStrongRelayAloneIsWeak)
{
    EXPECT_EQ(RemoteHostInSession(RemoteHostKind::UU, {158, 5}), RemoteEvidence::Strong);
    EXPECT_EQ(RemoteHostInSession(RemoteHostKind::UU, {7, 8}), RemoteEvidence::Strong);
    EXPECT_EQ(RemoteHostInSession(RemoteHostKind::UU, {1, 3}), RemoteEvidence::Weak); // relayed, UDP blocked
}

TEST(RemoteHost, ToDesk)
{
    EXPECT_EQ(RemoteHostInSession(RemoteHostKind::ToDesk, {0, 1}), RemoteEvidence::None);
    EXPECT_EQ(RemoteHostInSession(RemoteHostKind::ToDesk, {0, 2}), RemoteEvidence::Weak);
    EXPECT_EQ(RemoteHostInSession(RemoteHostKind::ToDesk, {2, 1}), RemoteEvidence::Strong);
}

TEST(RemoteHost, StrongTurnsOnAtOnceOffAfterTwoMisses)
{
    RemoteSessionLatch latch;
    EXPECT_FALSE(latch.Update(RemoteEvidence::None));
    EXPECT_TRUE(latch.Update(RemoteEvidence::Strong));
    EXPECT_TRUE(latch.Update(RemoteEvidence::None)); // one poll without: a relay reconnecting
    EXPECT_TRUE(latch.Update(RemoteEvidence::Strong));
    EXPECT_TRUE(latch.Update(RemoteEvidence::None));
    EXPECT_FALSE(latch.Update(RemoteEvidence::None));
}

TEST(RemoteHost, WeakNeedsTwoPollsInARow)
{
    RemoteSessionLatch latch;
    EXPECT_FALSE(latch.Update(RemoteEvidence::Weak)); // a link blinking once
    EXPECT_FALSE(latch.Update(RemoteEvidence::None));
    EXPECT_FALSE(latch.Update(RemoteEvidence::Weak));
    EXPECT_TRUE(latch.Update(RemoteEvidence::Weak));  // a relayed session
    EXPECT_TRUE(latch.Update(RemoteEvidence::Weak));
    EXPECT_TRUE(latch.Update(RemoteEvidence::None));
    EXPECT_FALSE(latch.Update(RemoteEvidence::None));
}
