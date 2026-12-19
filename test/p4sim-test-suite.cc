// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2025 TU Dresden. Author: Mingyu Ma <mingyu.ma@tu-dresden.de>

/*
 * Switch set-up: every architecture loads its P4 program and uses no BMv2 port
 * manager, Thrift ports never collide, a switch starts when nanomsg has no
 * socket left for its notifications, BmLogLevel controls the BMv2 pipeline log
 * (off by default), errors in a flow table are reported, and a switch runs
 * commands again during the simulation. WarnOnce() prints each warning once,
 * also from several threads at once. The version macros agree. The switches have
 * no ports, so no packet is sent, and only those of the two flow-table test
 * cases have a flow table and so a Thrift server.
 */

#include "ns3/core-module.h"
#include "ns3/network-module.h"
#include "ns3/p4-helper.h"
#include "ns3/p4-switch-core.h"
#include "ns3/p4-switch-net-device.h"
#include "ns3/p4sim-ns3-compat.h"
#include "ns3/p4sim-version.h"
#include "ns3/test.h"

#include <bm/bm_sim/dev_mgr.h>
#include <bm/bm_sim/logger.h>
#include <bm/config.h>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <map>
#include <netinet/in.h>
#include <set>
#include <sstream>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

// The test of nanomsg's socket limit calls nanomsg itself, which P4sim
// otherwise uses only through BMv2: it needs nanomsg's headers and library
// (P4SIM_HAVE_NANOMSG, from CMakeLists.txt) and a BMv2 built with nanomsg
#if defined(P4SIM_HAVE_NANOMSG) && defined(BM_NANOMSG_ON)
#define P4SIM_TEST_NANOMSG_LIMIT
#include <nanomsg/nn.h>
#include <nanomsg/pubsub.h>
#endif

using namespace ns3;

namespace
{

/// Test case that destroys the simulator in DoTeardown(), also after a failed assertion
class P4TestCase : public TestCase
{
  protected:
    using TestCase::TestCase;

    void DoTeardown() override
    {
        Simulator::Destroy();
    }
};

/// An initialized switch without ports; \p loader is its FlowTableLoader
Ptr<P4SwitchNetDevice>
CreateSwitch(uint32_t arch,
             const std::string& json,
             const std::string& logLevel = "off",
             const std::string& flowTable = "",
             const std::string& loader = "Auto")
{
    Ptr<Node> node = CreateObject<Node>();
    Ptr<P4SwitchNetDevice> sw = CreateObject<P4SwitchNetDevice>();
    sw->SetAttribute("P4SwitchArch", UintegerValue(arch));
    sw->SetAttribute("JsonPath", StringValue(json));
    sw->SetAttribute("FlowTablePath", StringValue(flowTable));
    sw->SetAttribute("FlowTableLoader", StringValue(loader));
    sw->SetAttribute("BmLogLevel", StringValue(logLevel));
    node->AddDevice(sw);
    sw->Initialize();
    return sw;
}

/// A TCP socket listening on a port the kernel picks; returns the socket (or -1)
int
ListenOnFreePort(int* port)
{
    int sock = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    socklen_t len = sizeof(addr);
    if (sock >= 0 && (::bind(sock, reinterpret_cast<sockaddr*>(&addr), len) != 0 ||
                      ::listen(sock, 1) != 0 ||
                      ::getsockname(sock, reinterpret_cast<sockaddr*>(&addr), &len) != 0))
    {
        ::close(sock);
        sock = -1;
    }
    if (sock >= 0)
    {
        *port = ntohs(addr.sin_port);
    }
    return sock;
}

/// Size and modification time of each BMv2 pipeline log in /tmp, by path
using LogFiles = std::map<std::string, std::pair<std::uintmax_t, std::filesystem::file_time_type>>;

/// The BMv2 pipeline logs in /tmp
LogFiles
PipelineLogs()
{
    namespace fs = std::filesystem;
    LogFiles logs;
    std::error_code ec;
    for (const fs::directory_entry& entry : fs::directory_iterator("/tmp", ec))
    {
        std::string name = entry.path().filename().string();
        if (name.rfind("bmv2-", 0) == 0 && name.find("-pipeline.log") != std::string::npos)
        {
            logs[entry.path().string()] = {entry.file_size(ec), entry.last_write_time(ec)};
        }
    }
    return logs;
}

/// True if BMv2 created or changed the pipeline log of Thrift port \p port since the
/// logs \p before were listed; removes the log
bool
PipelineLogWritten(int port, const LogFiles& before)
{
    namespace fs = std::filesystem;
    bool written = false;
    for (const char* suffix : {"", ".txt"})
    {
        fs::path log = "/tmp/bmv2-" + std::to_string(port) + "-pipeline.log" + suffix;
        std::error_code ec;
        if (fs::exists(log, ec))
        {
            auto old = before.find(log.string());
            auto now = std::make_pair(fs::file_size(log, ec), fs::last_write_time(log, ec));
            written = written || old == before.end() || old->second != now;
            fs::remove(log, ec);
        }
    }
    return written;
}

} // namespace

/**
 * \ingroup p4sim-tests
 * An architecture loads its P4 program. A JSON that fails to load aborts the
 * test runner, which fails the test too.
 */
class P4SwitchLoadTestCase : public P4TestCase
{
  public:
    /**
     * \param name architecture name
     * \param arch P4SwitchArch value (0 v1model, 1 PSA, 2 PNA)
     * \param json P4 JSON, relative to the test directory
     */
    P4SwitchLoadTestCase(const std::string& name, uint32_t arch, const std::string& json)
        : P4TestCase("Load the " + name + " program"),
          m_arch(arch),
          m_json(json)
    {
    }

  private:
    void DoRun() override
    {
        SetDataDir(NS_TEST_SOURCEDIR);
        Ptr<P4SwitchNetDevice> sw = CreateSwitch(m_arch, CreateDataDirFilename(m_json));
        NS_TEST_EXPECT_MSG_GT(sw->GetThriftPort(), 0, "The switch has no Thrift port");
    }

    uint32_t m_arch;    //!< P4SwitchArch value
    std::string m_json; //!< P4 JSON, relative to the test directory
};

/**
 * \ingroup p4sim-tests
 * P4sim moves the packets between BMv2 and ns-3 itself, so a switch of any
 * architecture has a BMv2 device manager without ports: it lists no port, and
 * adding one is unsupported. BMv2's default device manager (BMI) would try to
 * open the interface and fail with an error instead; its destructor crashes
 * with glibc 2.43 when, as in P4sim, it was never started.
 */
class P4NoBmv2PortsTestCase : public P4TestCase
{
  public:
    P4NoBmv2PortsTestCase()
        : P4TestCase("A switch has no BMv2 ports and no BMI device manager")
    {
    }

  private:
    void DoRun() override
    {
        SetDataDir(NS_TEST_SOURCEDIR);
        const std::map<uint32_t, std::string> jsons = {
            {0, "p4src/simple_v1model/simple_v1model.json"},
            {1, "p4src/simple_psa/simple_psa.json"},
            {2, "p4src/simple_pna/simple_pna.json"}};
        for (const auto& [arch, json] : jsons)
        {
            Ptr<P4SwitchNetDevice> sw = CreateSwitch(arch, CreateDataDirFilename(json));
            P4SwitchCore* core = sw->GetCore();
            NS_TEST_ASSERT_MSG_NE(core, nullptr, "No core for P4SwitchArch " << arch);
            NS_TEST_EXPECT_MSG_EQ(core->get_port_info().size(),
                                  0,
                                  "P4SwitchArch " << arch << " lists BMv2 ports");
            auto rc = core->port_add("p4sim-no-such-port", 7, {});
            NS_TEST_EXPECT_MSG_EQ(
                static_cast<int>(rc),
                static_cast<int>(bm::PacketDispatcherIface::ReturnCode::UNSUPPORTED),
                "P4SwitchArch " << arch << " uses a BMv2 device manager with ports");
        }
    }
};

/**
 * \ingroup p4sim-tests
 * Thrift ports: unique per switch, and a port another program listens on is skipped.
 * The search has 1000 ports at least: from a base close below the ports that
 * the system gives to outgoing connections, it goes on into them.
 * (An explicit ThriftPort is not tested here: picking a free port and then requesting
 * it races with other test processes.)
 */
class P4ThriftPortTestCase : public P4TestCase
{
  public:
    P4ThriftPortTestCase()
        : P4TestCase("Thrift ports are unique and skip ports in use")
    {
    }

  private:
    void DoRun() override
    {
        SetDataDir(NS_TEST_SOURCEDIR);
        std::string json = CreateDataDirFilename("p4src/simple_v1model/simple_v1model.json");

        Ptr<P4SwitchNetDevice> a = CreateSwitch(0, json);
        Ptr<P4SwitchNetDevice> b = CreateSwitch(0, json);
        NS_TEST_EXPECT_MSG_NE(a->GetThriftPort(), b->GetThriftPort(), "Two switches share a port");

        // Start the automatic search at a port another program listens on.
        int busy = 0;
        int sock = ListenOnFreePort(&busy);
        NS_TEST_ASSERT_MSG_GT(sock, -1, "Could not open a listening socket");
        if (sock < 0)
        {
            return;
        }
        ::setenv("P4SIM_THRIFT_PORT_BASE", std::to_string(busy).c_str(), 1);
        Ptr<P4SwitchNetDevice> c = CreateSwitch(0, json);
        ::unsetenv("P4SIM_THRIFT_PORT_BASE");
        ::close(sock);
        NS_TEST_EXPECT_MSG_GT(c->GetThriftPort(), busy, "A port in use was not skipped");

        // A base two ports below those of outgoing connections, where the
        // search stops unless that leaves it fewer than 1000 ports: it goes on
        // (the third switch found no port, which stops the program)
        int local = 32768;
        std::ifstream range("/proc/sys/net/ipv4/ip_local_port_range");
        int first = 0;
        // (not a start in the last ports, where the search ends at port 65535)
        if (range >> first && first > 2 && first <= 64000)
        {
            local = first;
        }
        ::setenv("P4SIM_THRIFT_PORT_BASE", std::to_string(local - 2).c_str(), 1);
        std::vector<Ptr<P4SwitchNetDevice>> switches;
        std::set<int> ports;
        for (int i = 0; i < 4; i++)
        {
            switches.push_back(CreateSwitch(0, json));
            ports.insert(switches.back()->GetThriftPort());
        }
        ::unsetenv("P4SIM_THRIFT_PORT_BASE");
        NS_TEST_EXPECT_MSG_EQ(ports.size(), 4, "Two switches share a port");
        NS_TEST_EXPECT_MSG_GT_OR_EQ(*ports.begin(), local - 2, "A port below the base");
        NS_TEST_EXPECT_MSG_GT_OR_EQ(*ports.rbegin(),
                                    local,
                                    "The search ended at the ports of outgoing connections");
    }
};

#ifdef P4SIM_TEST_NANOMSG_LIMIT
/**
 * \ingroup p4sim-tests
 * nanomsg has 512 sockets for a process, and BMv2 opens one per switch, for the
 * notifications that it publishes. A switch that finds none left starts without
 * that socket; BMv2 alone would end the process with an uncaught nn::exception.
 * The test takes the sockets that nanomsg has left instead of starting 512
 * switches. A switch with the socket knows its address, as BMv2's
 * bm_mgmt_get_info reports it. (Not built without nanomsg's headers, or with a
 * BMv2 that was built without nanomsg and so opens no such socket.)
 */
class P4NanomsgSocketLimitTestCase : public P4TestCase
{
  public:
    P4NanomsgSocketLimitTestCase()
        : P4TestCase("A switch starts when nanomsg has no socket left")
    {
    }

  private:
    void DoRun() override
    {
        SetDataDir(NS_TEST_SOURCEDIR);
        std::string json = CreateDataDirFilename("p4src/simple_v1model/simple_v1model.json");

        // The first switch of the process raises the limit of open files, which
        // the sockets below need
        Ptr<P4SwitchNetDevice> first = CreateSwitch(0, json);
        NS_TEST_EXPECT_MSG_EQ(first->GetCore()->get_notifications_addr(),
                              "ipc:///tmp/bmv2-" + std::to_string(first->GetThriftPort()) +
                                  "-notifications.ipc",
                              "A switch does not know its notification socket");

        std::vector<int> sockets;
        for (int s = nn_socket(AF_SP, NN_PUB); s >= 0; s = nn_socket(AF_SP, NN_PUB))
        {
            sockets.push_back(s);
        }
        // nanomsg's limit, and not that of the open files of the process, which
        // would stop the switch below
        std::vector<int> files;
        for (int i = 0; i < 16; i++)
        {
            files.push_back(::open("/dev/null", O_RDONLY));
        }
        const bool filesLeft = files.back() >= 0;
        for (int fd : files)
        {
            if (fd >= 0)
            {
                ::close(fd);
            }
        }
        Ptr<P4SwitchNetDevice> without;
        if (filesLeft)
        {
            without = CreateSwitch(0, json); // warns on std::cerr
        }
        for (int s : sockets)
        {
            nn_close(s);
        }
        if (!filesLeft)
        {
            std::cout << "Not tested: the process may not open the files of nanomsg's sockets"
                      << std::endl;
            return;
        }
        NS_TEST_EXPECT_MSG_GT(sockets.size(), 0, "nanomsg had no socket for the test");
        NS_TEST_ASSERT_MSG_NE(without->GetCore(), nullptr, "The switch has no core");
        NS_TEST_EXPECT_MSG_EQ(without->GetCore()->get_notifications_addr(),
                              "",
                              "The switch has a notification socket, although nanomsg had none");
        NS_TEST_EXPECT_MSG_NE(without->GetThriftPort(),
                              first->GetThriftPort(),
                              "Two switches share a port");

        Ptr<P4SwitchNetDevice> again = CreateSwitch(0, json);
        NS_TEST_EXPECT_MSG_NE(again->GetCore()->get_notifications_addr(),
                              "",
                              "A switch has no notification socket, although nanomsg has one");
    }
};
#endif // P4SIM_TEST_NANOMSG_LIMIT

/**
 * \ingroup p4sim-tests
 * A switch whose BmLogLevel is not set turns the BMv2 log off, so it writes no
 * pipeline log. The BMv2 logger is shared by all switches; the test first sets it
 * to debug, as a switch with BmLogLevel=debug would.
 */
class P4BmLogLevelDefaultTestCase : public P4TestCase
{
  public:
    P4BmLogLevelDefaultTestCase()
        : P4TestCase("BmLogLevel is off by default")
    {
    }

  private:
    void DoRun() override
    {
        SetDataDir(NS_TEST_SOURCEDIR);
        bm::Logger::set_log_level(bm::Logger::LogLevel::DEBUG);
        Ptr<Node> node = CreateObject<Node>();
        Ptr<P4SwitchNetDevice> sw = CreateObject<P4SwitchNetDevice>();
        sw->SetAttribute(
            "JsonPath",
            StringValue(CreateDataDirFilename("p4src/simple_v1model/simple_v1model.json")));
        sw->SetAttribute("FlowTablePath", StringValue(""));
        node->AddDevice(sw);
        sw->Initialize();
        NS_TEST_EXPECT_MSG_EQ(bm::Logger::get()->level(),
                              spdlog::level::off,
                              "The default BmLogLevel does not turn the BMv2 log off");
    }
};

/**
 * \ingroup p4sim-tests
 * Comments and empty lines of a flow table are skipped. A command that the runtime
 * CLI reports as an error is printed with its file and line, and the rest of the
 * file still runs, unless the CLI stops, as at the line EOF. A CLI that cannot run
 * is reported, too. The byte order mark that some editors write at the start of a
 * file is no error. The CLI gets no descriptor of the simulation, which would keep
 * it waiting for a Thrift server that has gone. (A flow table that cannot be opened
 * ends the process.)
 */
class P4FlowTableErrorsTestCase : public P4TestCase
{
  public:
    P4FlowTableErrorsTestCase()
        : P4TestCase("Errors in a flow table name its file and line")
    {
    }

  private:
    void DoRun() override
    {
        SetDataDir(NS_TEST_SOURCEDIR);
        std::string dir = CreateDataDirFilename("p4src/simple_v1model/");
        std::ostringstream errors;
        std::streambuf* cerrBuffer = std::cerr.rdbuf(errors.rdbuf());
        // The test macros evaluate their arguments twice on a failure, so each
        // flow table runs before, once
        Ptr<P4SwitchNetDevice> sw = CreateSwitch(0, dir + "simple_v1model.json");
        int status = sw->GetCore()->ExecuteCliCommands(dir + "flowtable_errors.txt");
        std::string path = std::getenv("PATH") ? std::getenv("PATH") : "";
        std::ostringstream noCli;
        std::cerr.rdbuf(noCli.rdbuf());
        setenv("PATH", "/nonexistent", 1);
        CreateSwitch(0, dir + "simple_v1model.json", "off", dir + "flowtable_0.txt", "Cli");
        setenv("PATH", path.c_str(), 1);
        std::ostringstream bomErrors;
        std::cerr.rdbuf(bomErrors.rdbuf());
        std::string bomTable = CreateTempDirFilename("flowtable_bom.txt");
        std::ofstream(bomTable)
            << "\xEF\xBB\xBF"
            << "table_add ipv4_nhop ipv4_forward 0x0a010101 => 00:00:00:00:00:01 0\n";
        Ptr<P4SwitchNetDevice> bom = CreateSwitch(0, dir + "simple_v1model.json");
        int bomStatus = bom->GetCore()->ExecuteCliCommands(bomTable);
        // The CLI's command shell lists the descriptors of the CLI, its parent
        std::ostringstream inheritErrors;
        std::cerr.rdbuf(inheritErrors.rdbuf());
        std::string marker = CreateTempDirFilename("p4sim-descriptor-marker");
        int markerFd = open(marker.c_str(), O_CREAT | O_RDONLY, 0600);
        std::string inheritTable = CreateTempDirFilename("flowtable_inherit.txt");
        std::ofstream(inheritTable) << "shell ls -l /proc/$PPID/fd | grep -q descriptor-marker"
                                    << " && echo 'Error: the CLI holds a descriptor'\n";
        Ptr<P4SwitchNetDevice> inherit = CreateSwitch(0, dir + "simple_v1model.json");
        int inheritStatus = inherit->GetCore()->ExecuteCliCommands(inheritTable);
        close(markerFd);
        std::cerr.rdbuf(cerrBuffer);

        NS_TEST_EXPECT_MSG_EQ(status, 1, "The status must tell that commands failed");
        NS_TEST_EXPECT_MSG_EQ(inheritStatus,
                              0,
                              "The CLI holds a descriptor: " << inheritErrors.str());
        NS_TEST_EXPECT_MSG_EQ(bomStatus, 0, "No command of the second table fails");

        NS_TEST_EXPECT_MSG_EQ(bomErrors.str(), "", "The byte order mark is no error");
        std::size_t bomEntries = 0;
        bom->GetCore()->mt_get_num_entries(0, "MyIngress.ipv4_nhop", &bomEntries);
        NS_TEST_EXPECT_MSG_EQ(bomEntries, 1, "The line with the byte order mark must run");

        NS_TEST_EXPECT_MSG_NE(noCli.str().find("flowtable_0.txt\n    simple_switch_CLI failed"),
                              std::string::npos,
                              "A missing CLI is not reported: " << noCli.str());

        std::size_t entries = 0;
        sw->GetCore()->mt_get_num_entries(0, "MyIngress.ipv4_nhop", &entries);
        NS_TEST_EXPECT_MSG_EQ(entries, 2, "The commands without errors must run");
        std::size_t lines = 0;
        for (char c : errors.str())
        {
            lines += (c == '\n');
        }
        NS_TEST_EXPECT_MSG_EQ(lines, 10, "Expected 5 errors with 2 lines each: " << errors.str());
        for (const std::string error :
             {":5: table_add no_such_table ipv4_forward 0x0a010103 => 00:00:00:00:00:03 2\n"
              "    Error: Invalid table name (no_such_table)",
              ":6: table_add ipv4_nhop ipv4_forward 0x0a010102 => 00:00:00:00:00:02\n"
              "    Error: Action MyIngress.ipv4_forward needs 2 parameters",
              ":7: no_such_command 1 2\n"
              "    *** Unknown syntax: no_such_command 1 2",
              ":8: table_add ipv4_nhop ipv4_forward 0x0a010101 => 00:00:00:00:00:01 0\n"
              "    Invalid table operation (DUPLICATE_ENTRY)",
              ":10: EOF\n"
              "    simple_switch_CLI stopped here, the rest of the file is skipped\n"})
        {
            NS_TEST_EXPECT_MSG_NE(errors.str().find("flowtable_errors.txt" + error),
                                  std::string::npos,
                                  "Not reported: " << error << "\nin: " << errors.str());
        }
    }
};

/**
 * \ingroup p4sim-tests
 * ExecuteCliCommands() runs again on a switch that ran its flow table at the
 * start, also during the simulation: the Thrift server of the switch starts
 * once. (A second server could not bind its port, and BMv2 ended the process.)
 */
class P4FlowTableAgainTestCase : public P4TestCase
{
  public:
    P4FlowTableAgainTestCase()
        : P4TestCase("Commands run again on a switch, also during the simulation")
    {
    }

  private:
    void DoRun() override
    {
        SetDataDir(NS_TEST_SOURCEDIR);
        std::string dir = CreateDataDirFilename("p4src/simple_v1model/");
        // flowtable_0.txt adds two entries to ipv4_nhop
        Ptr<P4SwitchNetDevice> sw =
            CreateSwitch(0, dir + "simple_v1model.json", "off", dir + "flowtable_0.txt");
        std::string table3 = CreateTempDirFilename("flowtable_again_3.txt");
        std::ofstream(table3) << "table_add ipv4_nhop ipv4_forward 0x0a010103 => "
                                 "00:00:00:00:00:05 0x2\n";
        std::string table4 = CreateTempDirFilename("flowtable_again_4.txt");
        std::ofstream(table4) << "table_add ipv4_nhop ipv4_forward 0x0a010104 => "
                                 "00:00:00:00:00:07 0x2\n";
        int status3 = -1;
        int status4 = -1;
        Simulator::Schedule(MilliSeconds(1),
                            [&]() { status3 = sw->GetCore()->ExecuteCliCommands(table3); });
        Simulator::Schedule(MilliSeconds(2),
                            [&]() { status4 = sw->GetCore()->ExecuteCliCommands(table4); });
        Simulator::Stop(MilliSeconds(10));
        Simulator::Run();

        NS_TEST_EXPECT_MSG_EQ(status3, 0, "The second flow table must run");
        NS_TEST_EXPECT_MSG_EQ(status4, 0, "The third flow table must run");
        std::size_t entries = 0;
        sw->GetCore()->mt_get_num_entries(0, "MyIngress.ipv4_nhop", &entries);
        NS_TEST_EXPECT_MSG_EQ(entries, 4, "Each flow table must add its entries");
    }
};

/**
 * \ingroup p4sim-tests
 * BmLogLevel: "off" writes no BMv2 pipeline log, "debug" does (loading the JSON
 * logs debug lines). A log file left by an earlier run, even a second ago, is not
 * mistaken for a new one: the logs are listed before the switch is created (its
 * Thrift port, and so its log's name, is known only then), and only a log that is
 * new or whose size or time changed counts.
 */
class P4BmLogLevelTestCase : public P4TestCase
{
  public:
    P4BmLogLevelTestCase()
        : P4TestCase("BmLogLevel=off writes no pipeline log")
    {
    }

  private:
    void DoRun() override
    {
        SetDataDir(NS_TEST_SOURCEDIR);
        std::string json = CreateDataDirFilename("p4src/simple_v1model/simple_v1model.json");
        for (const std::string level : {"off", "debug"})
        {
            LogFiles before = PipelineLogs();
            Ptr<P4SwitchNetDevice> sw = CreateSwitch(0, json, level);
            bm::Logger::get()->flush(); // buffered lines reach the file and update its time
            NS_TEST_EXPECT_MSG_EQ(PipelineLogWritten(sw->GetThriftPort(), before),
                                  (level != "off"),
                                  "Wrong pipeline log for BmLogLevel=" << level);
        }
    }
};

/**
 * \ingroup p4sim-tests
 * WarnOnce() from eight threads at once, as a runtime call (reset_state()) and
 * the simulation may warn at the same time: each of 200 warnings is printed
 * once, on a line of its own. Meanwhile stderr goes to a temporary file.
 */
class P4WarnOnceThreadsTestCase : public P4TestCase
{
  public:
    P4WarnOnceThreadsTestCase()
        : P4TestCase("WarnOnce from several threads at once prints each warning once")
    {
    }

  private:
    void DoRun() override
    {
        SetDataDir(NS_TEST_SOURCEDIR);
        Ptr<P4SwitchNetDevice> sw =
            CreateSwitch(0, CreateDataDirFilename("p4src/simple_v1model/simple_v1model.json"));
        P4SwitchCore* core = sw->GetCore();
        const std::string output = CreateTempDirFilename("warn-once.txt");
        std::cerr.flush();
        const int saved = ::dup(STDERR_FILENO);
        const int file = ::open(output.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        const bool redirected = saved >= 0 && file >= 0 && ::dup2(file, STDERR_FILENO) >= 0;
        if (file >= 0)
        {
            ::close(file);
        }
        NS_TEST_ASSERT_MSG_EQ(redirected, true, "Cannot write stderr to " << output);
        std::vector<std::thread> threads;
        for (int t = 0; t < 8; t++)
        {
            threads.emplace_back([core]() {
                for (int i = 0; i < 200; i++)
                {
                    core->WarnOnce("test warning " + std::to_string(i));
                }
            });
        }
        for (std::thread& thread : threads)
        {
            thread.join();
        }
        std::cerr.flush();
        ::dup2(saved, STDERR_FILENO);
        ::close(saved);

        // Exactly the 200 warnings, once each: a missing warning and another
        // line would also give 200 different lines
        std::map<std::string, int> expected;
        for (int i = 0; i < 200; i++)
        {
            expected["P4sim warning: switch " + std::to_string(core->m_p4SwitchId) +
                     ": test warning " + std::to_string(i)] = 1;
        }
        std::map<std::string, int> printed;
        std::ifstream in(output);
        for (std::string line; std::getline(in, line);)
        {
            printed[line]++;
        }
        NS_TEST_EXPECT_MSG_EQ(printed.size(), 200, "Not 200 different lines");
        bool once = true;
        for (const auto& [line, count] : printed)
        {
            once = once && count == 1;
        }
        NS_TEST_EXPECT_MSG_EQ(once, true, "A warning was printed more than once");
        NS_TEST_EXPECT_MSG_EQ((printed == expected), true, "Not the 200 warnings of the switch");
    }
};

/**
 * \ingroup p4sim-tests
 * P4Helper's ASCII trace writes the switch events (SwitchEvent), which carry
 * an ID and a message: one line each, with the trace's path when the helper
 * writes several devices to one stream. (It connected the packet sinks of
 * AsciiTraceHelper, which do not fit the trace, and the simulation stopped.)
 */
class P4HelperAsciiTestCase : public P4TestCase
{
  public:
    P4HelperAsciiTestCase()
        : P4TestCase("P4Helper's ASCII trace writes the switch events")
    {
    }

  private:
    void DoRun() override
    {
        SetDataDir(NS_TEST_SOURCEDIR);
        P4Helper p4;
        p4.SetDeviceAttribute(
            "JsonPath",
            StringValue(CreateDataDirFilename("p4src/simple_v1model/simple_v1model.json")));
        p4.SetDeviceAttribute("BmLogLevel", StringValue("off"));
        Ptr<Node> node = CreateObject<Node>();
        NetDeviceContainer devices = p4.Install(node);
        Ptr<P4SwitchNetDevice> sw = DynamicCast<P4SwitchNetDevice>(devices.Get(0));
        NS_TEST_ASSERT_MSG_NE(sw, nullptr, "No switch");

        const std::string own = CreateTempDirFilename("p4-helper-ascii.tr");
        p4.EnableAscii(own, sw, true); // a file of its own, no path in the lines
        const std::string shared = CreateTempDirFilename("p4-helper-ascii-shared.tr");
        AsciiTraceHelper ascii;
        p4.EnableAscii(ascii.CreateFileStream(shared), devices);

        Simulator::Schedule(MilliSeconds(1), [sw]() { sw->EmitSwitchEvent(7, "hello"); });
        Simulator::Run();
        Simulator::Destroy();

        auto read = [](const std::string& path) {
            std::ifstream file(path);
            std::ostringstream text;
            text << file.rdbuf();
            return text.str();
        };
        std::ostringstream path;
        path << "/NodeList/" << node->GetId() << "/DeviceList/" << sw->GetIfIndex()
             << "/$ns3::P4SwitchNetDevice/SwitchEvent";
        NS_TEST_EXPECT_MSG_EQ(read(own), "e 0.001 7 hello\n", "Wrong line in " << own);
        NS_TEST_EXPECT_MSG_EQ(read(shared),
                              "e 0.001 " + path.str() + " 7 hello\n",
                              "Wrong line in " << shared);
    }
};

/**
 * \ingroup p4sim-tests
 * P4Helper's ASCII trace from several threads at once, as under Unison, whose
 * systems emit the events of their switches in threads of their own: two
 * switches write to one stream, from four threads each, and each event gives
 * one whole line. (The lines were written without a lock.)
 */
class P4HelperAsciiThreadsTestCase : public P4TestCase
{
  public:
    P4HelperAsciiThreadsTestCase()
        : P4TestCase("P4Helper's ASCII trace keeps its lines whole when threads share a stream")
    {
    }

  private:
    void DoRun() override
    {
        SetDataDir(NS_TEST_SOURCEDIR);
        P4Helper p4;
        p4.SetDeviceAttribute(
            "JsonPath",
            StringValue(CreateDataDirFilename("p4src/simple_v1model/simple_v1model.json")));
        p4.SetDeviceAttribute("BmLogLevel", StringValue("off"));
        NetDeviceContainer devices;
        for (int n = 0; n < 2; n++)
        {
            devices.Add(p4.Install(CreateObject<Node>()));
        }
        const std::string path = CreateTempDirFilename("p4-helper-ascii-threads.tr");
        AsciiTraceHelper ascii;
        Ptr<OutputStreamWrapper> stream = ascii.CreateFileStream(path);
        p4.EnableAscii(stream, devices);

        constexpr int events = 2000;
        std::map<std::string, int> expected;
        std::vector<std::thread> threads;
        for (uint32_t t = 0; t < 8; t++)
        {
            Ptr<NetDevice> device = devices.Get(t % 2);
            std::ostringstream prefix;
            prefix << "e 0 /NodeList/" << device->GetNode()->GetId() << "/DeviceList/"
                   << device->GetIfIndex() << "/$ns3::P4SwitchNetDevice/SwitchEvent " << t
                   << " event ";
            for (int i = 0; i < events; i++)
            {
                expected[prefix.str() + std::to_string(i)] = 1;
            }
            // A raw pointer: a Ptr would change the device's count in the thread
            P4SwitchNetDevice* sw = PeekPointer(DynamicCast<P4SwitchNetDevice>(device));
            threads.emplace_back([sw, t]() {
                for (int i = 0; i < events; i++)
                {
                    sw->EmitSwitchEvent(t, "event " + std::to_string(i));
                }
            });
        }
        for (std::thread& thread : threads)
        {
            thread.join();
        }
        stream->GetStream()->flush();
        Simulator::Destroy();

        std::map<std::string, int> printed;
        std::ifstream in(path);
        for (std::string line; std::getline(in, line);)
        {
            printed[line]++;
        }
        int wrong = 0;
        for (const auto& [line, count] : printed)
        {
            wrong += expected.count(line) && count == 1 ? 0 : count;
        }
        NS_TEST_EXPECT_MSG_EQ(printed.size(), expected.size(), "Not one line per event");
        NS_TEST_EXPECT_MSG_EQ(wrong, 0, "Lines that are not an event, or repeated");
    }
};

/**
 * \ingroup p4sim-tests
 * The version macros (ns3/p4sim-version.h): P4SIM_VERSION_STRING is
 * "MAJOR.MINOR.PATCH", with "+dev" on main between releases, and
 * P4SIM_VERSION_AT_LEAST() compares with the numbers.
 */
class P4VersionTestCase : public TestCase
{
  public:
    P4VersionTestCase()
        : TestCase("The version macros agree with each other")
    {
    }

  private:
    void DoRun() override
    {
        NS_TEST_EXPECT_MSG_EQ((P4SIM_VERSION_DEV == 0 || P4SIM_VERSION_DEV == 1),
                              true,
                              "P4SIM_VERSION_DEV is " << P4SIM_VERSION_DEV);
        const std::string expected =
            std::to_string(P4SIM_VERSION_MAJOR) + "." + std::to_string(P4SIM_VERSION_MINOR) + "." +
            std::to_string(P4SIM_VERSION_PATCH) + (P4SIM_VERSION_DEV ? "+dev" : "");
        NS_TEST_EXPECT_MSG_EQ(std::string(P4SIM_VERSION_STRING),
                              expected,
                              "P4SIM_VERSION_STRING does not match the numbers");
        NS_TEST_EXPECT_MSG_EQ(
            P4SIM_VERSION_AT_LEAST(P4SIM_VERSION_MAJOR, P4SIM_VERSION_MINOR, P4SIM_VERSION_PATCH),
            true,
            "The version itself");
        NS_TEST_EXPECT_MSG_EQ(P4SIM_VERSION_AT_LEAST(P4SIM_VERSION_MAJOR,
                                                     P4SIM_VERSION_MINOR,
                                                     P4SIM_VERSION_PATCH + 1),
                              false,
                              "The next patch version");
        NS_TEST_EXPECT_MSG_EQ(P4SIM_VERSION_AT_LEAST(P4SIM_VERSION_MAJOR + 1, 0, 0),
                              false,
                              "The next major version");
        NS_TEST_EXPECT_MSG_EQ(P4SIM_VERSION_AT_LEAST(2, 4, 0), true, "Not before 2.4.0");
    }
};

/**
 * \ingroup p4sim-tests
 * Switch set-up tests.
 */
class P4simTestSuite : public TestSuite
{
  public:
    P4simTestSuite()
        : TestSuite("p4sim", TestSuite::Type::UNIT)
    {
        AddTestCase(
            new P4SwitchLoadTestCase("v1model", 0, "p4src/simple_v1model/simple_v1model.json"),
            P4SIM_TEST_QUICK);
        AddTestCase(new P4SwitchLoadTestCase("PSA", 1, "p4src/simple_psa/simple_psa.json"),
                    P4SIM_TEST_QUICK);
        AddTestCase(new P4SwitchLoadTestCase("PNA", 2, "p4src/simple_pna/simple_pna.json"),
                    P4SIM_TEST_QUICK);
        AddTestCase(new P4NoBmv2PortsTestCase, P4SIM_TEST_QUICK);
        AddTestCase(new P4ThriftPortTestCase, P4SIM_TEST_QUICK);
#ifdef P4SIM_TEST_NANOMSG_LIMIT
        AddTestCase(new P4NanomsgSocketLimitTestCase, P4SIM_TEST_QUICK);
#endif
        AddTestCase(new P4BmLogLevelTestCase, P4SIM_TEST_QUICK);
        AddTestCase(new P4BmLogLevelDefaultTestCase, P4SIM_TEST_QUICK);
        AddTestCase(new P4FlowTableErrorsTestCase, P4SIM_TEST_QUICK);
        AddTestCase(new P4FlowTableAgainTestCase, P4SIM_TEST_QUICK);
        AddTestCase(new P4WarnOnceThreadsTestCase, P4SIM_TEST_QUICK);
        AddTestCase(new P4HelperAsciiTestCase, P4SIM_TEST_QUICK);
        AddTestCase(new P4HelperAsciiThreadsTestCase, P4SIM_TEST_QUICK);
        AddTestCase(new P4VersionTestCase, P4SIM_TEST_QUICK);
    }
};

static P4simTestSuite g_p4simTestSuite; //!< Static variable for test initialization
