/*
 * Copyright (c) 2025 TU Dresden
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Authors: Mingyu Ma <mingyu.ma@tu-dresden.de>
 */

#ifndef P4_PROGRAM_CORE_H
#define P4_PROGRAM_CORE_H

#include "ns3/nstime.h"
#include "ns3/p4-switch-net-device.h"
#include "ns3/packet.h"
#include "ns3/simulator.h"

#include <atomic>
#include <bm/bm_sim/packet.h>
#include <bm/bm_sim/phv.h>
#include <bm/bm_sim/switch.h>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace apache
{
namespace thrift
{
class TProcessor;
class TMultiplexedProcessor;

namespace server
{
class TServer;
} // namespace server
} // namespace thrift
} // namespace apache

class P4RuntimeCallTestCase;
class P4OtherSystemCallTestCase;
class P4OtherSystemMeterTestCase;
class P4OtherSystemQueueTestCase;
class P4RateChangeRetryTestCase;
class P4ThriftQueuedCallTestCase;
class P4ThriftLockProbe;
class P4WarnOnceThreadsTestCase;

namespace ns3
{

class P4SwitchCore;

/**
 * @ingroup p4sim
 * @brief A P4 program running on BMv2 in an ns-3 simulation.
 *
 * The target supplies the packet path and the state of its ports and queues.
 * Call StopThriftServices() before destroying the target and its handlers.
 */
class P4ProgramCore : public bm::Switch
{
  public:
    /**
     * @brief Initialize the switch with the P4 program
     *
     * It also seeds GetRandomEngine() from ns-3's seed and run.
     *
     * @param jsonPath the path to the JSON file
     * @return void
     */
    void InitializeSwitchFromP4Json(const std::string& jsonPath);

    /**
     * @brief Look for a primitive that the P4 program calls and this architecture lacks
     *
     * BMv2 finds a primitive by its name alone: a PNA program that calls
     * recirculate() meets the recirculate of v1model, and BMv2 reports a wrong
     * number of parameters. InitializeSwitchFromP4Json() ends the simulation
     * with this message instead, before BMv2 reads the program.
     *
     * @param jsonPath the path to the JSON file
     * @return a message that names the first such call, its source line and
     *         what to use instead; empty if there is none
     */
    std::string CheckPrimitives(const std::string& jsonPath) const;

    /**
     * @brief The random number engine of the P4 program of this switch
     *
     * random() of v1model and the Random extern of PSA and PNA draw from it.
     * InitializeSwitchFromP4Json() seeds it from ns-3's seed and run number
     * (RngSeedManager, or --RngSeed and --RngRun) and from the node id and device
     * index of the switch. So a simulation gives the same random numbers every
     * time it runs with the same seed and run, each switch draws its own, and a
     * switch created during the simulation does not change those of the others.
     * A program swap keeps the engine.
     *
     * @return the engine
     */
    std::mt19937_64& GetRandomEngine();

    /**
     * @brief The random number engine of the switch that is loading a P4 program
     *
     * BMv2 creates the primitives and externs of a program while a switch loads
     * it (InitializeSwitchFromP4Json(), load_new_config()), in the thread that
     * loads it. random() and the Random extern take the engine of their switch
     * from here then.
     *
     * @return the engine of that switch; outside a load, a process-wide engine
     */
    static std::mt19937_64& LoadingRandomEngine();

    /**
     * @brief Whether direct meters count simulation time
     *
     * execute_meter() of v1model and the Meter extern of PSA and PNA always
     * count simulation time. A direct meter (direct_meter of v1model) runs
     * inside BMv2's match table, which takes the time from BMv2's meters:
     * from the first switch on, P4sim makes them count simulation time, if
     * BMv2 can (patches/bmv2-meter-clock.patch, which install.sh and the
     * Dockerfile apply). With another BMv2 a direct meter counts wall-clock
     * time, and a switch whose program has one warns.
     *
     * @return true if the installed BMv2 has the patch
     */
    static bool DirectMetersCountSimulationTime();

    /**
     * @brief Set the BMv2 log level used by InitializeSwitchFromP4Json()
     * @param level one of "trace", "debug", "info", "notice", "warn", "error",
     *        "critical", "alert", "emerg" or "off" (default). With "off", no
     *        pipeline log file is written.
     * @note The BMv2 logger is shared by all switches of a process, so the level
     *       of the switch initialized last applies to all of them.
     */
    void SetBmLogLevel(const std::string& level);

    /**
     * @brief Choose the Thrift port, before InitializeSwitchFromP4Json() is called
     * @param port the port to use, or 0 (default) for the first free port starting
     *        at $P4SIM_THRIFT_PORT_BASE (9090 if unset)
     *
     * A port is free if no other p4sim process has reserved it (lock file
     * /tmp/p4sim-thrift-<port>.lock, held until the process exits) and no other
     * program listens on it. The port also names the BMv2 IPC sockets and the
     * pipeline log file, so those do not collide either.
     */
    void SetThriftPort(uint16_t port);

    /**
     * @brief Get the Thrift port of this switch
     * @return the port, or 0 before InitializeSwitchFromP4Json() is called
     */
    int GetThriftPort() const;

    /**
     * @brief Choose the address that the Thrift server listens on, before it starts
     * @param address an IPv4 or IPv6 address or a host name, such as 127.0.0.1
     *        for this machine alone; empty (the default) for all addresses, as
     *        BMv2's simple_switch does
     *
     * The runtime CLI that the switch runs (ExecuteCliCommands()) connects to
     * this address. For a host name, Thrift listens on one of its addresses only
     * (an IPv6 one first): "localhost" may give ::1 alone, so prefer an IP
     * address. An address with other characters than letters, digits, '.', ':'
     * and '-' ends the simulation. Once the server starts, setting a different
     * address ends the simulation. Setting the same address again is allowed.
     */
    void SetThriftAddress(const std::string& address);

    /**
     * @brief Stop the Thrift server of this switch; call it before the switch is
     *        destroyed (P4SwitchNetDevice::DoDispose() does), not in a runtime call
     *
     * The server takes no client any more and interrupts the reads of its
     * connections; the connection of a call that runs now is shut down, also if
     * the call waits for its client to send the rest or to read the reply, and
     * the call ends first. Once the switch marks its services as stopping,
     * a call still waiting for the service lock cannot run, even if fully
     * buffered. Its connection ends or it gets a "destroyed" error. The server
     * closes its port and its connections, and its threads end: a runtime CLI
     * that comes later cannot connect, and never reaches the freed switch. The
     * switch does not serve again: StartThriftServer() does nothing afterwards,
     * also if the server had not started. Each switch guards its services with
     * a lock of its own: a client of another switch, also one that stops in the
     * middle of a call, holds up neither the calls of this switch nor its stop.
     */
    void StopThriftServices();

    /**
     * @brief Choose how LoadFlowTableToSwitch() runs the flow table (the
     *        FlowTableLoader attribute of P4SwitchNetDevice)
     * @param loader FLOW_TABLE_AUTO (the default) or FLOW_TABLE_CLI
     */
    void SetFlowTableLoader(P4SwitchNetDevice::FlowTableLoader loader);

    /**
     * @brief Start the Thrift server of this switch, unless it was started or
     *        stopped (StopThriftServices()) already
     *
     * A runtime CLI or controller of your own can then connect to
     * GetThriftPort(). The first runtime CLI that runs on the switch
     * (ExecuteCliCommands()) starts it too, and P4SwitchNetDevice does at
     * start-up with its StartThriftServer attribute. Each switch has a server
     * of its own, with its services only, which runs until
     * StopThriftServices(). Call it after InitializeSwitchFromP4Json(). It
     * returns once the server listens, and ends the simulation if the server
     * cannot listen on the port. A server that fails later, or stops taking
     * clients without StopThriftServices(), ends the process with a message.
     */
    void StartThriftServer();

    /**
     * @brief Whether the Thrift server of this switch was started
     *
     * StartThriftServer() starts it, also the first runtime CLI that runs on
     * the switch (ExecuteCliCommands()).
     *
     * @return true once it was started, also after StopThriftServices()
     */
    bool IsThriftServerStarted() const;

    /**
     * @brief Initialize the switch from command line options
     * @param argc the number of command line arguments
     * @param argv the command line arguments
     * @return int the status code
     */
    int InitFromCommandLineOptions(int argc, char* argv[]);

    /**
     * @brief Execute the CLI commands from a file
     *
     * Empty lines and lines that start with '#' are skipped. A command that the
     * CLI reports as an error is printed with its line number, and the rest of
     * the file runs. A file that cannot be read ends the simulation. It can be
     * called again later in the simulation: the first call starts the Thrift
     * server of the switch, and the later calls use it.
     *
     * @param commandsFile the path to the CLI commands file, empty for none
     * @return 0 if every command ran without an error, 1 otherwise
     */
    int ExecuteCliCommands(const std::string& commandsFile);

    /**
     * @brief Returns the elapsed time since the switch started.
     *
     * This function calculates the difference between the current simulation time
     * (in nanoseconds, SimulationNow()) and the recorded start timestamp of the
     * switch. Notice the p4 only support 48-bit timestamp, so the timestamp will be
     * truncated to 48-bit.
     *
     * @return The elapsed time in nanoseconds as a 64-bit unsigned integer.
     */
    uint64_t GetTimeStamp();

    /**
     * @brief The current simulation time of this switch
     *
     * The switch reads the simulation clock through this function. A runtime
     * call runs outside the simulation (GetRuntimeCallProgram()). A simulator with
     * a clock per thread (HasThreadClocks()) has none for it: then it gets the
     * time at which the switch last read the clock. ExecuteCliCommands()
     * samples the clock before running the CLI. An event of another system
     * (IsOutsideOwnEvents()) reads the last sample without updating it, even
     * when it runs the CLI. With any other simulator, runtime calls read the
     * single simulation clock.
     *
     * @return the simulation time
     */
    Time SimulationNow();

    /**
     * @brief Whether the simulator has a clock per thread
     *
     * The multithreaded and the hybrid simulator of Unison for ns-3, which the
     * user chooses (MtpInterface::Enable()), run the events in several threads
     * and have no clock and no events for any other thread. Then a runtime call
     * reads the time through SimulationNow() and leaves the simulator's events
     * alone. With any other simulator, ns-3's default among them, a runtime call
     * uses the simulator.
     *
     * @return whether the simulator of the switch has a clock per thread
     */
    bool HasThreadClocks() const;

    /// @return the program whose Thrift call this thread runs, or nullptr
    static P4ProgramCore* GetRuntimeCallProgram();

    /**
     * @brief Whether the caller runs outside the events of this switch's system
     *
     * True in a runtime call (GetRuntimeCallProgram()). With a simulator that has
     * a clock per thread (HasThreadClocks()), also in an event of a node of
     * another system, such as a P4Controller callback that a switch of another
     * system raised: that event runs in another thread, and may neither
     * schedule nor cancel the events of this switch. Such a caller changes the
     * switch as a runtime call does: the learning table erases the entries
     * it forgets at its next event, a swap takes place at the next packet
     * event of the switch, and SimulationNow() gives the time at which the
     * switch last read its clock. With any other simulator, only a runtime call
     * is outside.
     *
     * @return whether the caller runs outside the events of this switch's system
     */
    bool IsOutsideOwnEvents() const;

    // === override ===
    /**
     * @brief Ignore packets passed to BMv2's receive hook.
     *
     * BMv2 requires this override. P4sim's device manager has no BMv2 ports.
     * P4SwitchNetDevice delivers frames to P4SwitchCore::ReceivePacket().
     *
     * @param port_num the port number
     * @param buffer the buffer
     * @param len the length of the buffer
     * @return Always 0.
     */
    int receive_(uint32_t port_num, const char* buffer, int len) override;

    /**
     * @brief Call this function after initialization of the switch to start the switch
     */
    void start_and_return_() override;

    /**
     *  @brief Notify the switch of a configuration swap
     */
    void swap_notify_() override;

    /**
     * @brief Load a new P4 program for a later swap_configs() (BMv2 runtime API;
     *        also behind the runtime CLI and P4Controller::LoadNewConfig())
     * @param newConfig the BMv2 JSON of the program
     * @return SUCCESS, or the BMv2 error (CONFIG_SWAP_DISABLED without EnableSwap)
     */
    bm::RuntimeInterface::ErrorCode load_new_config(const std::string& newConfig) override;

    // === Counters and meters of the runtime API (runtime CLI, P4RuntimeApi) ===
    // A PSA or PNA program declares Counter and Meter as externs, which keep
    // their own arrays (utils/psa_externs). As in BMv2's psa_switch, these calls
    // reach the extern of that name; any other name goes to BMv2's counter and
    // meter arrays, as before (v1model, direct counters and meters).

    /// @brief Read a counter (runtime API)
    bm::Counter::CounterErrorCode read_counters(
        bm::cxt_id_t cxt_id,
        const std::string& counter_name,
        size_t index,
        bm::MatchTableAbstract::counter_value_t* bytes,
        bm::MatchTableAbstract::counter_value_t* packets) override;

    /// @brief Reset all counters of a counter array (runtime API)
    bm::Counter::CounterErrorCode reset_counters(bm::cxt_id_t cxt_id,
                                                 const std::string& counter_name) override;

    /// @brief Write a counter (runtime API)
    bm::Counter::CounterErrorCode write_counters(
        bm::cxt_id_t cxt_id,
        const std::string& counter_name,
        size_t index,
        bm::MatchTableAbstract::counter_value_t bytes,
        bm::MatchTableAbstract::counter_value_t packets) override;

    /// @brief Set the rates of all meters of a meter array (runtime API)
    bm::Meter::MeterErrorCode meter_array_set_rates(
        bm::cxt_id_t cxt_id,
        const std::string& meter_name,
        const std::vector<bm::Meter::rate_config_t>& configs) override;

    /// @brief Set the rates of one meter (runtime API)
    bm::Meter::MeterErrorCode meter_set_rates(
        bm::cxt_id_t cxt_id,
        const std::string& meter_name,
        size_t idx,
        const std::vector<bm::Meter::rate_config_t>& configs) override;

    /// @brief Read the rates of one meter (runtime API)
    bm::Meter::MeterErrorCode meter_get_rates(
        bm::cxt_id_t cxt_id,
        const std::string& meter_name,
        size_t idx,
        std::vector<bm::Meter::rate_config_t>* configs) override;

    /// @brief Unset the rates of one meter (runtime API)
    bm::Meter::MeterErrorCode meter_reset_rates(bm::cxt_id_t cxt_id,
                                                const std::string& meter_name,
                                                size_t idx) override;

    /**
     * @brief Find a field of the user metadata in a P4 program
     * @param config the BMv2 JSON of the program
     * @param name the name: "rank" finds "<struct type>.rank" of the user
     *        metadata, the full name "<struct type>.rank" that field alone
     * @param attribute the attribute that gave the name ("RankField"), for the message
     * @param field gets its name in the PHV, "scalars.<struct type>.rank"
     * @return an error message (no such field, several, more than 64 bits);
     *         empty if \p field is set
     */
    static std::string FindMetadataField(const std::string& config,
                                         const std::string& name,
                                         const std::string& attribute,
                                         std::string* field);

  protected:
    /// @param netDevice the device running the program
    /// @param enableSwap whether BMv2 may replace the program
    P4ProgramCore(P4SwitchNetDevice* netDevice, bool enableSwap);
    ~P4ProgramCore() override = default;

    /// @return the core loading a program in this thread, or nullptr
    static P4ProgramCore* GetLoadingProgram();

    /// Load a file for the switch whose mirroring and queue commands it may contain.
    int LoadFlowTable(P4SwitchCore& core, const std::string& flowTablePath);

    /// Clear action selector groups and reset BMv2 under the caller's learning lock.
    bm::RuntimeInterface::ErrorCode ResetProgramState();

    /**
     * @brief Add the Thrift services of the target to the Thrift server of this
     * switch, such as "simple_switch" for the commands that simple_switch_CLI adds
     * to the runtime CLI, with AddThriftService() (not BMv2's
     * bm_runtime::add_service(): the server of a switch does not use BMv2's
     * processor). StartThriftServer() calls it before the server starts. The
     * default adds none.
     */
    virtual void AddThriftServices();

    /**
     * @brief Add a Thrift service to the Thrift server of this switch, guarded:
     * it runs a call only until StopThriftServices()
     * @param name the name of the service, as the runtime CLI asks for it
     * @param processor the Thrift processor of the service
     */
    void AddThriftService(const std::string& name,
                          std::shared_ptr<apache::thrift::TProcessor> processor);

    /**
     * @brief The primitives that this architecture lacks, for CheckPrimitives()
     * @return for each primitive (as the P4 JSON names it), what the message
     *         suggests instead. The default is none.
     */
    virtual std::map<std::string, std::string> GetMissingPrimitives() const;

    /// Warn if the program has a direct meter and BMv2's meters count wall-clock
    /// time (see DirectMetersCountSimulationTime())
    void CheckDirectMeters();

    /// Serialize runtime calls with other systems only on a simulator with per-thread clocks.
    std::unique_lock<std::mutex> LockForSystems(std::mutex& mutex) const
    {
        return HasThreadClocks() ? std::unique_lock<std::mutex>(mutex)
                                 : std::unique_lock<std::mutex>();
    }

    /// Print a warning on stderr, once per switch and text; also from a runtime
    /// call, while the simulation runs
    void WarnOnce(const std::string& message);

    /// A field of the PHV, found by its name once per program: the index of its
    /// header in the PHV and its offset in the header. Every PHV of a program
    /// has the same headers, so these find the field in any of them without
    /// the string hash and map lookup of PHV::get_field(name). Each core finds
    /// the fields it uses on every packet at the first packet after the start
    /// and after a swap (ProgramSwapped()).
    struct PhvField
    {
        int header{-1}; ///< the header's index in the PHV; -1: the program has no such field
        int offset{0};  ///< the field's offset in its header

        /// @return the program has the field
        bool Exists() const
        {
            return header >= 0;
        }

        /// @param phv a PHV of the program
        /// @return the field in \p phv
        bm::Field& In(bm::PHV* phv) const
        {
            return phv->get_field(static_cast<bm::header_id_t>(header), offset);
        }
    };

    /**
     * @brief Find a field by name in a PHV
     * @param phv a PHV of the program
     * @param name the field's name, also an alias (intrinsic_metadata.*); empty: none
     * @return its header and offset; header -1 if the program has no such field
     */
    static PhvField FindField(bm::PHV* phv, const std::string& name);

    /**
     * @param field a field of the program
     * @param name its name, for the message
     * @return \p field; ends the simulation if the program has no such field
     */
    PhvField Required(PhvField field, std::string_view name) const;

    /// Copy the bytes of a BMv2 packet into an ns-3 packet.
    static Ptr<Packet> MakeNs3Packet(std::unique_ptr<bm::Packet>&& bm_packet)
    {
        // Create a new ns3::Packet using the data buffer
        char* bm_buf = bm_packet.get()->data();
        size_t len = bm_packet.get()->get_data_size();
        Ptr<Packet> ns_packet = Create<Packet>((uint8_t*)(bm_buf), len);

        return ns_packet;
    }

    /**
     * @brief Copy an ns-3 frame into a new packet of the program.
     * @param nsPacket the frame
     * @param inPort its ingress port
     * @param beforeCreate record the packet ID after copying the frame
     * @return the BMv2 packet
     */
    template <typename BeforeCreate>
    std::unique_ptr<bm::Packet> MakeBmPacket(const Ptr<Packet>& nsPacket,
                                             int inPort,
                                             BeforeCreate beforeCreate)
    {
        int len = nsPacket->GetSize();
        // The frame goes straight into the buffer of the BMv2 packet, behind 512 bytes
        // of room for headers that the program adds
        bm::PacketBuffer buffer(len + 512);
        nsPacket->CopyData(reinterpret_cast<uint8_t*>(buffer.push(len)), len);
        beforeCreate(m_packetId);
        std::unique_ptr<bm::Packet> bm_packet(
            new_packet_ptr(inPort, m_packetId++, len, std::move(buffer)));

        return bm_packet;
    }

    int m_p4SwitchId;                     //!< ID of the switch
    P4SwitchNetDevice* m_switchNetDevice; //!< Pointer to the switch net device
    std::string m_thriftCommand;          //!< Thrift command

    std::mutex m_configMutex; ///< Guards transitions between load, swap request and swap
    std::atomic<bool> m_newConfigLoaded{false}; //!< load_new_config() succeeded, no swap since

  private:
    /// Put their switch into the mode of a simulator with a clock per thread
    friend class ::P4RuntimeCallTestCase;
    friend class ::P4OtherSystemCallTestCase;
    friend class ::P4OtherSystemMeterTestCase;
    friend class ::P4OtherSystemQueueTestCase;
    friend class ::P4RateChangeRetryTestCase;
    /// Holds the service lock while a write queues and the switch starts stopping
    friend class ::P4ThriftQueuedCallTestCase;
    /// Tells whether a call holds the service lock
    friend class ::P4ThriftLockProbe;
    /// Calls WarnOnce() from several threads
    friend class ::P4WarnOnceThreadsTestCase;

    /// Finish target initialization while the newly loaded program is still in scope.
    virtual void OnProgramLoaded(const std::string& jsonPath) = 0;

    /**
     * @brief Print the commands that the runtime CLI reported as errors, with
     * the file and the line, and the command at which it stopped
     * @param file the path to the CLI commands file
     * @param commands the line number and text of each command given to the CLI
     * @param output what the CLI printed
     * @return whether an error was printed
     */
    bool ReportCliErrors(const std::string& file,
                         const std::vector<std::pair<uint32_t, std::string>>& commands,
                         const std::string& output) const;

    /**
     * @brief Read the commands of a flow table file: without empty lines,
     * comments and the byte order mark of UTF-8, and without spaces at the end.
     * A file that cannot be read ends the simulation.
     * @param file the path to the file
     * @return the line number and text of each command
     */
    std::vector<std::pair<uint32_t, std::string>> ReadFlowTable(const std::string& file) const;

    /**
     * @brief Run commands in the runtime CLI (see ExecuteCliCommands())
     * @param file the path to their file, for the messages
     * @param commands the line number and text of each command
     * @return 0 if every command ran without an error, 1 otherwise
     */
    int RunCli(const std::string& file,
               const std::vector<std::pair<uint32_t, std::string>>& commands);

    P4SwitchNetDevice::FlowTableLoader m_flowTableLoader{
        P4SwitchNetDevice::FLOW_TABLE_AUTO}; //!< see SetFlowTableLoader()

    std::mt19937_64 m_randomEngine;           //!< Random numbers of the P4 program
    int m_thriftPort{0};                      //!< Thrift port of the switch (allocated at init)
    bool m_thriftServerStarted{false};        //!< StartThriftServer() started the Thrift server
    uint16_t m_requestedThriftPort{0};        //!< Requested Thrift port, 0 = automatic
    std::string m_thriftAddress;              //!< see SetThriftAddress(); empty = all addresses
    std::string m_bmLogLevel{"off"};          //!< BMv2 log level
    uint64_t m_packetId{0};                   //!< Packet ID
    uint64_t m_startTimestamp;                //!< Start time of the switch
    std::atomic<int64_t> m_clock{0};          //!< SimulationNow() last read, in time steps
    bool m_threadClocks{false};               //!< the simulator has a clock per thread
    uint32_t m_nodeId{Simulator::NO_CONTEXT}; //!< ID of the switch's node, if it has one
    /// No parser for the options of a target: InitFromCommandLineOptions()
    /// takes BMv2's own options only
    bm::TargetParserBasic* m_argParser{nullptr};

    /**
     * @brief Register the Thrift services of this switch, guarded (see
     * StopThriftServices()): BMv2's "standard" and "simple_pre"/"simple_pre_lag",
     * and those of the target (AddThriftServices()). ServeThrift() calls it
     * before the server's thread starts.
     */
    void GuardThriftServices();

    /**
     * @brief Run the Thrift server of this switch in a thread of its own, with
     *        its services (GuardThriftServices()), and wait until it listens
     * @param port the Thrift port
     */
    void ServeThrift(int port);

    /// Shared by the switch and its service processors (see StopThriftServices())
    struct ThriftGuard
    {
        std::mutex mutex; ///< held while a call runs, and while the switch stops its services
        bool live{true};  ///< the switch runs calls (under mutex)
        /// For the two below. Taken alone, or by a call under mutex; never the
        /// other way round.
        std::mutex socketMutex;
        int callSocket{-1};   ///< the socket of the call that runs now, or -1
        bool stopping{false}; ///< StopThriftServices() has begun
    };
    class GuardedProcessor; //!< runs a call of a Thrift service while its switch is alive
    /// Held while a call of a Thrift service of this switch runs; shared with
    /// the processors of the services (GuardThriftServices()). Null before.
    std::shared_ptr<ThriftGuard> m_thriftGuard;
    /// The services of the Thrift server, by name (AddThriftService())
    std::shared_ptr<apache::thrift::TMultiplexedProcessor> m_thriftProcessor;
    std::shared_ptr<apache::thrift::server::TServer> m_thriftServer; //!< see ServeThrift()
    std::thread m_thriftThread; //!< runs m_thriftServer until StopThriftServices()
    /// StopThriftServices() was called: the switch does not serve again, and the
    /// server's thread tells a stop from a failure by it
    std::atomic<bool> m_thriftStopped{false};

    std::set<std::string> m_warnings; //!< printed by WarnOnce()
    std::mutex m_warningsMutex; //!< guards m_warnings: a runtime call may warn (reset_state())

    /// The action profiles whose groups reset_state() could not delete, since
    /// a table_clear left them in use: BMv2 keeps their handles, and reading
    /// their groups would write past the end of a vector. load_new_config()
    /// empties it.
    std::set<std::string> m_staleGroupHandles;
    /// Guards m_staleGroupHandles: the runtime CLI calls reset_state() from the
    /// Thrift server's thread
    std::mutex m_staleGroupHandlesMutex;
};

} // namespace ns3

#endif // P4_PROGRAM_CORE_H
