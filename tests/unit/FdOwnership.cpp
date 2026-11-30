#include <gtest/gtest.h>

#include <hyprwire/hyprwire.hpp>
#include <hyprwire/core/types/MessageMagic.hpp>
#include <hyprutils/os/FileDescriptor.hpp>

#include "core/client/ClientObject.hpp"
#include "core/client/ClientSocket.hpp"
#include "core/message/messages/GenericProtocolMessage.hpp"
#include "core/message/messages/Hello.hpp"
#include "core/message/messages/NewObject.hpp"
#include "core/socket/SocketHelpers.hpp"

#include <array>

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

using namespace Hyprwire;
using namespace Hyprutils::OS;

class CFdOwnershipSpec : public IProtocolObjectSpec {
  public:
    std::string objectName() override {
        return "object";
    }

    const std::vector<SMethod>& c2s() override {
        return m_methods;
    }

    const std::vector<SMethod>& s2c() override {
        return m_methods;
    }

  private:
    std::vector<SMethod> m_methods = {SMethod{.idx = 0, .params = {HW_MESSAGE_MAGIC_TYPE_FD}}};
};

class CFdOwnershipTest : public testing::Test {
  protected:
    void SetUp() override {
        int fds[2] = {-1, -1};
        ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds), 0);
        m_ours   = CFileDescriptor{fds[0]};
        m_theirs = CFileDescriptor{fds[1]};

        ASSERT_EQ(pipe2(fds, O_CLOEXEC), 0);
        m_pipeRead  = CFileDescriptor{fds[0]};
        m_pipeWrite = CFileDescriptor{fds[1]};
    }

    // sends data along with our only write end of the pipe
    void sendWithPipe(const std::vector<uint8_t>& data) {
        iovec                                                         io      = {.iov_base = const_cast<uint8_t*>(data.data()), .iov_len = data.size()};
        alignas(cmsghdr) std::array<uint8_t, CMSG_SPACE(sizeof(int))> control = {};
        msghdr                                                        msg     = {.msg_iov = &io, .msg_iovlen = 1, .msg_control = control.data(), .msg_controllen = control.size()};

        auto*                                                         cmsg = CMSG_FIRSTHDR(&msg);
        cmsg->cmsg_level                                                   = SOL_SOCKET;
        cmsg->cmsg_type                                                    = SCM_RIGHTS;
        cmsg->cmsg_len                                                     = CMSG_LEN(sizeof(int));
        *rc<int*>(CMSG_DATA(cmsg))                                         = m_pipeWrite.get();

        ASSERT_EQ(sendmsg(m_theirs.get(), &msg, 0), sc<ssize_t>(data.size()));
        m_pipeWrite.reset();
    }

    // the pipe only hangs up once nobody holds a write end
    bool pipeClosed() {
        pollfd pfd = {.fd = m_pipeRead.get(), .events = POLLIN, .revents = 0};
        return poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLHUP);
    }

    CFileDescriptor m_ours, m_theirs, m_pipeRead, m_pipeWrite;
};

TEST_F(CFdOwnershipTest, ServerClosesStrayFds) {
    auto server = IServerSocket::open();
    ASSERT_NE(server->addClient(m_ours.take()), nullptr);

    sendWithPipe(CHelloMessage().m_data);
    EXPECT_FALSE(pipeClosed());

    server->dispatchEvents(false);
    EXPECT_TRUE(pipeClosed());
}

TEST_F(CFdOwnershipTest, ServerClosesFdsOfMalformedMessages) {
    auto server = IServerSocket::open();
    ASSERT_NE(server->addClient(m_ours.take()), nullptr);

    sendWithPipe({0xFF, HW_MESSAGE_MAGIC_END});
    server->dispatchEvents(false);
    EXPECT_TRUE(pipeClosed());
}

TEST_F(CFdOwnershipTest, ServerClosesFdsForUnknownObjects) {
    auto server = IServerSocket::open();
    ASSERT_NE(server->addClient(m_ours.take()), nullptr);

    sendWithPipe({HW_MESSAGE_TYPE_GENERIC_PROTOCOL_MESSAGE, HW_MESSAGE_MAGIC_TYPE_OBJECT, 9, 0, 0, 0, HW_MESSAGE_MAGIC_TYPE_UINT, 0, 0, 0, 0, HW_MESSAGE_MAGIC_TYPE_FD,
                  HW_MESSAGE_MAGIC_END});
    server->dispatchEvents(false);
    EXPECT_TRUE(pipeClosed());
}

TEST_F(CFdOwnershipTest, DeferredCallsKeepTheirFd) {
    auto client = reinterpretPointerCast<CClientSocket>(IClientSocket::open(m_ours.take()));
    ASSERT_NE(client, nullptr);
    parseFromFd(m_theirs);

    auto object    = makeShared<CClientObject>(client);
    object->m_self = object;
    object->m_spec = makeShared<CFdOwnershipSpec>();
    object->m_seq  = 5;
    client->m_objects.emplace_back(object);

    // no id yet, so the call has to wait
    ASSERT_EQ(write(m_pipeWrite.get(), "pipe!", 5), 5);
    const int NUMBER = m_pipeRead.get();
    object->call(0, NUMBER);
    ASSERT_EQ(client->m_pendingOutgoing.size(), 1u);

    // the number now refers to something else
    m_pipeRead.reset();
    const CFileDescriptor REUSED{open("/dev/null", O_RDONLY | O_CLOEXEC)};
    ASSERT_EQ(REUSED.get(), NUMBER);

    const auto REPLY = CNewObjectMessage(5, 9).m_data;
    ASSERT_EQ(write(m_theirs.get(), REPLY.data(), REPLY.size()), sc<ssize_t>(REPLY.size()));
    ASSERT_TRUE(client->dispatchEvents(false));

    const auto SENT = parseFromFd(m_theirs);
    ASSERT_EQ(SENT.fds.size(), 1u);

    char buf[8] = {0};
    EXPECT_EQ(read(SENT.fds.front().get(), buf, sizeof(buf)), 5);
    EXPECT_STREQ(buf, "pipe!");
}
