#include <gtest/gtest.h>
#include <gmock/gmock.h>

/* L2mcOrch's tables and Orch's executors: both before anything else
 * includes l2mcorch.h or orch.h */
#define private public
#define protected public
#include "directory.h"
#include "orch.h"
#include "l2mcorch.h"
#undef protected
#undef private
#include "ut_helper.h"
#include "dbconnector.h"
#include "mock_orchagent_main.h"
#include "mock_orch_test.h"
#include "mock_table.h"
#include "stporch.h"

#include <map>
#include <set>

extern L2mcOrch *gL2mcOrch;

/* L2mcOrch's reference counts when a port is a group member and a multicast
 * router port at once, and a bridge port removed while members still name
 * it: the sequence that, on a Celestica DX010 (2026-11-14), left a port's
 * m_l2mc_count above zero with no member left, and the next VLAN move with
 * its bridge port admin down and reused by the VLAN added after. */
namespace l2mcorch_test
{
    using namespace std;
    using namespace swss;
    using namespace mock_orch_test;

    static const string G1 = "224.0.1.1";
    static const string G2 = "224.0.1.22";
    static const string G3 = "224.0.1.60";
    static const string PC1 = "PortChannel1";

    /* The chip's L2MC objects, as far as the test needs them: every member
     * and the bridge port it outputs to. */
    static map<sai_object_id_t, sai_object_id_t> g_members;
    static sai_object_id_t g_next_oid = 0x7700000000000001;

    /* The Broadcom legacy-TH SAI's L2MC member on a LAG, as measured on a
     * DX010 (2026-11-15, docs/drivers/sonic.md 8.16): one egress per LAG
     * member distributing when the member is made, never updated; a removal
     * takes one egress per member distributing then, in turn, and is refused
     * SAI_STATUS_ITEM_NOT_FOUND at the first it never added (the ones before
     * it already gone). */
    struct LagMember { sai_object_id_t lag; sai_object_id_t port; bool egress_disabled; };
    static map<sai_object_id_t, LagMember> g_lag_members;
    static map<sai_object_id_t, set<sai_object_id_t>> g_egress;
    static set<pair<sai_object_id_t, uint32_t>> g_entries; /* (bv_id, group) */
    static sai_lag_api_t *g_org_lag_api;

    static sai_status_t ut_create_lag_member(sai_object_id_t *oid, sai_object_id_t sw, uint32_t count, const sai_attribute_t *attrs)
    {
        sai_status_t status = g_org_lag_api->create_lag_member(oid, sw, count, attrs);
        if (status != SAI_STATUS_SUCCESS)
            return status;
        LagMember m = { SAI_NULL_OBJECT_ID, SAI_NULL_OBJECT_ID, false };
        for (uint32_t i = 0; i < count; i++)
        {
            if (attrs[i].id == SAI_LAG_MEMBER_ATTR_LAG_ID)
                m.lag = attrs[i].value.oid;
            if (attrs[i].id == SAI_LAG_MEMBER_ATTR_PORT_ID)
                m.port = attrs[i].value.oid;
            if (attrs[i].id == SAI_LAG_MEMBER_ATTR_EGRESS_DISABLE)
                m.egress_disabled = attrs[i].value.booldata;
        }
        g_lag_members[*oid] = m;
        return status;
    }
    static sai_status_t ut_remove_lag_member(sai_object_id_t oid)
    {
        g_lag_members.erase(oid);
        return g_org_lag_api->remove_lag_member(oid);
    }
    static sai_status_t ut_set_lag_member_attribute(sai_object_id_t oid, const sai_attribute_t *attr)
    {
        if (attr->id == SAI_LAG_MEMBER_ATTR_EGRESS_DISABLE && g_lag_members.count(oid))
            g_lag_members[oid].egress_disabled = attr->value.booldata;
        return g_org_lag_api->set_lag_member_attribute(oid, attr);
    }

    /* The ports a member on this bridge port egresses to now: a LAG's
     * distributing members, a port itself; empty for a bridge port no
     * port has any more. */
    static set<sai_object_id_t> distributing(sai_object_id_t bridge_port)
    {
        set<sai_object_id_t> ports;
        for (const auto &p : gPortsOrch->m_portList)
        {
            if (p.second.m_bridge_port_id != bridge_port)
                continue;
            if (p.second.m_type == Port::LAG)
            {
                for (const auto &m : g_lag_members)
                {
                    if (m.second.lag == p.second.m_lag_id && !m.second.egress_disabled)
                        ports.insert(m.second.port);
                }
            }
            else
            {
                ports.insert(p.second.m_port_id);
            }
        }
        return ports;
    }

    static sai_status_t ut_create_l2mc_group(sai_object_id_t *oid, sai_object_id_t, uint32_t, const sai_attribute_t *)
    {
        *oid = g_next_oid++;
        return SAI_STATUS_SUCCESS;
    }
    static sai_status_t ut_remove_l2mc_group(sai_object_id_t)
    {
        return SAI_STATUS_SUCCESS;
    }
    static sai_status_t ut_create_l2mc_group_member(sai_object_id_t *oid, sai_object_id_t, uint32_t count, const sai_attribute_t *attrs)
    {
        sai_object_id_t out = SAI_NULL_OBJECT_ID;
        for (uint32_t i = 0; i < count; i++)
        {
            if (attrs[i].id == SAI_L2MC_GROUP_MEMBER_ATTR_L2MC_OUTPUT_ID)
                out = attrs[i].value.oid;
        }
        if (out == SAI_NULL_OBJECT_ID)
            return SAI_STATUS_INVALID_PARAMETER;
        *oid = g_next_oid++;
        g_members[*oid] = out;
        g_egress[*oid] = distributing(out);
        return SAI_STATUS_SUCCESS;
    }
    static sai_status_t ut_remove_l2mc_group_member(sai_object_id_t oid)
    {
        auto m = g_members.find(oid);
        if (m == g_members.end())
            return SAI_STATUS_ITEM_NOT_FOUND;
        for (auto p : distributing(m->second))
        {
            if (!g_egress[oid].erase(p))
                return SAI_STATUS_ITEM_NOT_FOUND;
        }
        g_members.erase(m);
        g_egress.erase(oid);
        return SAI_STATUS_SUCCESS;
    }
    static sai_status_t ut_create_l2mc_entry(const sai_l2mc_entry_t *e, uint32_t, const sai_attribute_t *)
    {
        g_entries.insert({ e->bv_id, e->destination.addr.ip4 });
        return SAI_STATUS_SUCCESS;
    }
    static sai_status_t ut_remove_l2mc_entry(const sai_l2mc_entry_t *e)
    {
        return g_entries.erase({ e->bv_id, e->destination.addr.ip4 }) ? SAI_STATUS_SUCCESS : SAI_STATUS_ITEM_NOT_FOUND;
    }
    static sai_status_t ut_get_switch_attribute(sai_object_id_t, uint32_t, sai_attribute_t *)
    {
        return SAI_STATUS_SUCCESS;
    }
    static sai_status_t ut_flush_fdb_entries(sai_object_id_t, uint32_t, const sai_attribute_t *)
    {
        return SAI_STATUS_SUCCESS;
    }

    class L2mcOrchTest : public MockOrchTest
    {
    protected:
        sai_l2mc_group_api_t ut_group_api, *org_group_api;
        sai_l2mc_api_t ut_entry_api, *org_entry_api;
        sai_switch_api_t ut_switch_api, *org_switch_api;
        sai_fdb_api_t ut_fdb_api, *org_fdb_api;
        sai_lag_api_t ut_lag_api;

        void ApplyInitialConfigs() override
        {
            Table port_table = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
            Table vlan_table = Table(m_app_db.get(), APP_VLAN_TABLE_NAME);
            Table vlan_member_table = Table(m_app_db.get(), APP_VLAN_MEMBER_TABLE_NAME);

            auto ports = ut_helper::getInitialSaiPorts();
            port_table.set(ETHERNET0, ports[ETHERNET0]);
            port_table.set(ETHERNET4, ports[ETHERNET4]);
            port_table.set(ETHERNET8, ports[ETHERNET8]);
            port_table.set(ETHERNET12, ports[ETHERNET12]);
            port_table.set("PortConfigDone", { { "count", to_string(1) } });
            port_table.set("PortInitDone", { {} });

            for (const auto &v : { VLAN_1000, VLAN_2000 })
            {
                vlan_table.set(v, { { "admin_status", "up" }, { "mtu", "9100" }, { "mac", "02:00:00:00:00:01" } });
            }
            const string sep = vlan_member_table.getTableNameSeparator();
            vlan_member_table.set(VLAN_1000 + sep + ETHERNET0, { { "tagging_mode", "untagged" } });
            vlan_member_table.set(VLAN_1000 + sep + ETHERNET4, { { "tagging_mode", "untagged" } });

            gPortsOrch->addExistingData(&port_table);
            gPortsOrch->addExistingData(&vlan_table);
            gPortsOrch->addExistingData(&vlan_member_table);
            static_cast<Orch *>(gPortsOrch)->doTask();
        }

        void PostSetUp() override
        {
            g_members.clear();
            g_egress.clear();
            g_entries.clear();
            g_lag_members.clear();

            g_org_lag_api = sai_lag_api;
            ut_lag_api = *sai_lag_api;
            ut_lag_api.create_lag_member = ut_create_lag_member;
            ut_lag_api.remove_lag_member = ut_remove_lag_member;
            ut_lag_api.set_lag_member_attribute = ut_set_lag_member_attribute;
            sai_lag_api = &ut_lag_api;

            org_group_api = sai_l2mc_group_api;
            ut_group_api = {};
            ut_group_api.create_l2mc_group = ut_create_l2mc_group;
            ut_group_api.remove_l2mc_group = ut_remove_l2mc_group;
            ut_group_api.create_l2mc_group_member = ut_create_l2mc_group_member;
            ut_group_api.remove_l2mc_group_member = ut_remove_l2mc_group_member;
            sai_l2mc_group_api = &ut_group_api;

            org_entry_api = sai_l2mc_entry_api;
            ut_entry_api = {};
            ut_entry_api.create_l2mc_entry = ut_create_l2mc_entry;
            ut_entry_api.remove_l2mc_entry = ut_remove_l2mc_entry;
            sai_l2mc_entry_api = &ut_entry_api;

            org_switch_api = sai_switch_api;
            ut_switch_api = *sai_switch_api;
            ut_switch_api.get_switch_attribute = ut_get_switch_attribute;
            sai_switch_api = &ut_switch_api;

            org_fdb_api = sai_fdb_api;
            ut_fdb_api = *sai_fdb_api;
            ut_fdb_api.flush_fdb_entries = ut_flush_fdb_entries;
            sai_fdb_api = &ut_fdb_api;

            vector<string> stp_tables = { "STP_TABLE", "STP_VLAN_INSTANCE_TABLE", "STP_PORT_STATE_TABLE",
                                          "STP_FASTAGEING_FLUSH_TABLE", "STP_INST_PORT_FLUSH_TABLE" };
            gStpOrch = new StpOrch(m_app_db.get(), m_state_db.get(), stp_tables);

            vector<string> l2mc_tables = { APP_L2MC_VLAN_TABLE_NAME, APP_L2MC_MEMBER_TABLE_NAME,
                                           APP_L2MC_MROUTER_TABLE_NAME, APP_L2MC_SUPPRESS_TABLE_NAME };
            gL2mcOrch = new L2mcOrch(m_app_db.get(), l2mc_tables);
        }

        void PreTearDown() override
        {
            delete gL2mcOrch;
            gL2mcOrch = nullptr;
            delete gStpOrch;
            gStpOrch = nullptr;
            sai_l2mc_group_api = org_group_api;
            sai_l2mc_entry_api = org_entry_api;
            sai_switch_api = org_switch_api;
            sai_fdb_api = org_fdb_api;
            sai_lag_api = g_org_lag_api;
        }

        void l2mc(const string &table, const string &key, const string &op)
        {
            auto consumer = dynamic_cast<Consumer *>(gL2mcOrch->getExecutor(table));
            consumer->addToSync({ { key, op, {} } });
            static_cast<Orch *>(gL2mcOrch)->doTask();
        }
        void member(const string &group, const string &port, const string &op)
        {
            l2mc(APP_L2MC_MEMBER_TABLE_NAME, VLAN_1000 + ":0.0.0.0:" + group + ":" + port, op);
        }
        void mrouter(const string &port, const string &op)
        {
            l2mc(APP_L2MC_MROUTER_TABLE_NAME, VLAN_1000 + ":" + port + ":V4", op);
        }
        void vlanMembers(deque<KeyOpFieldsValuesTuple> entries)
        {
            auto consumer = dynamic_cast<Consumer *>(gPortsOrch->getExecutor(APP_VLAN_MEMBER_TABLE_NAME));
            consumer->addToSync(entries);
            static_cast<Orch *>(gPortsOrch)->doTask();
        }
        void lag(const string &lag_alias, const string &op)
        {
            auto consumer = dynamic_cast<Consumer *>(gPortsOrch->getExecutor(APP_LAG_TABLE_NAME));
            consumer->addToSync({ { lag_alias, op, { { "admin_status", "up" }, { "mtu", "9100" } } } });
            static_cast<Orch *>(gPortsOrch)->doTask();
        }
        void lagMember(const string &lag_alias, const string &port_alias, const string &status)
        {
            auto consumer = dynamic_cast<Consumer *>(gPortsOrch->getExecutor(APP_LAG_MEMBER_TABLE_NAME));
            if (status.empty())
                consumer->addToSync({ { lag_alias + ":" + port_alias, DEL_COMMAND, {} } });
            else
                consumer->addToSync({ { lag_alias + ":" + port_alias, SET_COMMAND, { { "status", status } } } });
            static_cast<Orch *>(gPortsOrch)->doTask();
        }
        /* the egress ports of the one SAI member on this port's bridge port */
        set<sai_object_id_t> egress(const string &alias)
        {
            sai_object_id_t bp = port(alias).m_bridge_port_id;
            for (const auto &m : g_members)
            {
                if (m.second == bp)
                    return g_egress[m.first];
            }
            return {};
        }
        /* an entry is recorded exactly while the chip has it */
        void expectEntriesInChip()
        {
            size_t recorded = 0;
            for (const auto &v : gL2mcOrch->m_syncdL2mcEntries)
            {
                Port vlan = port(v.first);
                for (const auto &e : v.second)
                {
                    recorded++;
                    EXPECT_TRUE(g_entries.count({ vlan.m_vlan_info.vlan_oid, e.first.group_address.getV4Addr() }))
                        << e.first.group_address.to_string() << " recorded, not in the chip";
                }
            }
            EXPECT_EQ(g_entries.size(), recorded);
        }
        /* PortChannel1 = Ethernet8 + Ethernet12, tagged in Vlan1000 beside
         * the ports; Ethernet12 distributing too or not */
        void lagUp(bool both)
        {
            lag(PC1, SET_COMMAND);
            lagMember(PC1, ETHERNET8, "enabled");
            lagMember(PC1, ETHERNET12, both ? "enabled" : "disabled");
            vlanMembers({ { VLAN_1000 + ":" + PC1, SET_COMMAND, { { "tagging_mode", "tagged" } } } });
        }
        size_t pendingL2mcMembers()
        {
            auto consumer = dynamic_cast<Consumer *>(gL2mcOrch->getExecutor(APP_L2MC_MEMBER_TABLE_NAME));
            return consumer->m_toSync.size();
        }
        size_t pendingVlanMembers()
        {
            auto consumer = dynamic_cast<Consumer *>(gPortsOrch->getExecutor(APP_VLAN_MEMBER_TABLE_NAME));
            return consumer->m_toSync.size();
        }

        Port port(const string &alias)
        {
            Port p;
            EXPECT_TRUE(gPortsOrch->getPort(alias, p));
            return p;
        }
        /* SAI members whose output is the port's bridge port */
        size_t chipMembers(const string &alias)
        {
            sai_object_id_t bp = port(alias).m_bridge_port_id;
            size_t n = 0;
            for (const auto &m : g_members)
                n += m.second == bp;
            return n;
        }
        bool bridgePortUp(const string &alias)
        {
            sai_attribute_t attr;
            attr.id = SAI_BRIDGE_PORT_ATTR_ADMIN_STATE;
            EXPECT_EQ(sai_bridge_api->get_bridge_port_attribute(port(alias).m_bridge_port_id, 1, &attr), SAI_STATUS_SUCCESS);
            return attr.value.booldata;
        }
        /* every group's ref_count is its group members, router ports not */
        void expectRefCounts()
        {
            for (const auto &v : gL2mcOrch->m_syncdL2mcEntries)
            {
                for (const auto &e : v.second)
                {
                    int members = 0;
                    for (const auto &m : e.second.l2mc_group_members)
                        members += m.second.is_l2mc_member;
                    EXPECT_EQ(e.second.ref_count, members) << e.first.group_address.to_string();
                }
            }
        }
    };

    /* The DX010's 09:11-09:12 sequence: Ethernet32 a static member of the
     * reserved groups beside the uplink, learned as a router port on a loop,
     * a member of a group it had only as a router port, then its link down:
     * l2mcd's member deletes arrive while it is still a router port, the
     * router port's delete after them. */
    TEST_F(L2mcOrchTest, RouterPortThatIsAMemberGoesDown)
    {
        member(G1, ETHERNET0, SET_COMMAND);
        member(G1, ETHERNET4, SET_COMMAND);
        member(G2, ETHERNET0, SET_COMMAND);
        member(G2, ETHERNET4, SET_COMMAND);
        member(G3, ETHERNET0, SET_COMMAND);
        mrouter(ETHERNET4, SET_COMMAND); /* joins G3 as a router port */
        ASSERT_EQ(chipMembers(ETHERNET4), 3u);
        EXPECT_EQ(port(ETHERNET4).m_l2mc_count, 3u);
        member(G3, ETHERNET4, SET_COMMAND); /* a member of G3 too */
        EXPECT_EQ(chipMembers(ETHERNET4), 3u);
        EXPECT_EQ(port(ETHERNET4).m_l2mc_count, 3u);
        expectRefCounts();

        member(G1, ETHERNET4, DEL_COMMAND);
        member(G2, ETHERNET4, DEL_COMMAND);
        member(G3, ETHERNET4, DEL_COMMAND);
        expectRefCounts();
        mrouter(ETHERNET4, DEL_COMMAND);

        EXPECT_EQ(chipMembers(ETHERNET4), 0u);
        EXPECT_EQ(port(ETHERNET4).m_l2mc_count, 0u);
        EXPECT_EQ(chipMembers(ETHERNET0), 3u);
        EXPECT_EQ(port(ETHERNET0).m_l2mc_count, 3u);
        expectRefCounts();

        /* the native VLAN move that found the bridge port refused */
        vlanMembers({ { VLAN_1000 + ":" + ETHERNET4, DEL_COMMAND, {} },
                      { VLAN_2000 + ":" + ETHERNET4, SET_COMMAND, { { "tagging_mode", "untagged" } } } });
        EXPECT_EQ(pendingVlanMembers(), 0u);
        EXPECT_TRUE(bridgePortUp(ETHERNET4));
    }

    /* A router port that becomes a member, then stops being a router port
     * first: the member stays, counted once, and goes with its delete. */
    TEST_F(L2mcOrchTest, RouterPortLeavesBeforeTheMember)
    {
        member(G1, ETHERNET0, SET_COMMAND);
        mrouter(ETHERNET4, SET_COMMAND);
        member(G1, ETHERNET4, SET_COMMAND);
        mrouter(ETHERNET4, DEL_COMMAND);
        EXPECT_EQ(chipMembers(ETHERNET4), 1u);
        EXPECT_EQ(port(ETHERNET4).m_l2mc_count, 1u);
        member(G1, ETHERNET4, DEL_COMMAND);
        EXPECT_EQ(chipMembers(ETHERNET4), 0u);
        EXPECT_EQ(port(ETHERNET4).m_l2mc_count, 0u);
        expectRefCounts();
    }

    /* The port leaves its only VLAN for another while l2mcd has not yet
     * deleted its members there (the driver deleted the static rows just
     * before): the members go with the VLAN membership, the bridge port is
     * removed and made again, up, and l2mcd's late deletes find nothing. */
    TEST_F(L2mcOrchTest, PortLeavesItsVlanWithMembersLeft)
    {
        member(G1, ETHERNET0, SET_COMMAND);
        member(G1, ETHERNET4, SET_COMMAND);
        member(G2, ETHERNET4, SET_COMMAND);
        mrouter(ETHERNET4, SET_COMMAND);
        sai_object_id_t before = port(ETHERNET4).m_bridge_port_id;

        vlanMembers({ { VLAN_1000 + ":" + ETHERNET4, DEL_COMMAND, {} },
                      { VLAN_2000 + ":" + ETHERNET4, SET_COMMAND, { { "tagging_mode", "untagged" } } } });
        EXPECT_EQ(pendingVlanMembers(), 0u);
        EXPECT_NE(port(ETHERNET4).m_bridge_port_id, before);
        EXPECT_TRUE(bridgePortUp(ETHERNET4));
        EXPECT_EQ(port(ETHERNET4).m_l2mc_count, 0u);
        for (const auto &m : g_members)
            EXPECT_NE(m.second, before);
        EXPECT_TRUE(gL2mcOrch->m_syncdL2mcEntries[VLAN_1000].count(L2mcGroupKey(VLAN_1000, IpAddress("0.0.0.0"), IpAddress(G1))));
        EXPECT_FALSE(gL2mcOrch->m_syncdL2mcEntries[VLAN_1000].count(L2mcGroupKey(VLAN_1000, IpAddress("0.0.0.0"), IpAddress(G2))));
        expectRefCounts();

        member(G1, ETHERNET4, DEL_COMMAND);
        member(G2, ETHERNET4, DEL_COMMAND);
        mrouter(ETHERNET4, DEL_COMMAND);
        EXPECT_EQ(port(ETHERNET4).m_l2mc_count, 0u);
        EXPECT_EQ(port(ETHERNET0).m_l2mc_count, 1u);
        expectRefCounts();
    }

    /* A tagged VLAN taken off a port that keeps another: its members in that
     * VLAN go with it, the bridge port stays. */
    TEST_F(L2mcOrchTest, PortLeavesOneOfTwoVlans)
    {
        vlanMembers({ { VLAN_2000 + ":" + ETHERNET4, SET_COMMAND, { { "tagging_mode", "tagged" } } } });
        member(G1, ETHERNET4, SET_COMMAND);
        sai_object_id_t before = port(ETHERNET4).m_bridge_port_id;
        vlanMembers({ { VLAN_1000 + ":" + ETHERNET4, DEL_COMMAND, {} } });
        EXPECT_EQ(pendingVlanMembers(), 0u);
        EXPECT_EQ(port(ETHERNET4).m_bridge_port_id, before);
        EXPECT_TRUE(bridgePortUp(ETHERNET4));
        EXPECT_EQ(chipMembers(ETHERNET4), 0u);
        EXPECT_EQ(port(ETHERNET4).m_l2mc_count, 0u);
    }

    /* The DX010's uplink, 2026-11-15: its reserved groups' members made while
     * one member distributed, the second distributing minutes later, a
     * member removed after that. Each time the LAG's distributing set
     * changes its L2MC members are made again, so they reach every
     * distributing port and come out. */
    TEST_F(L2mcOrchTest, LagGainsADistributingMember)
    {
        lagUp(false);
        member(G1, PC1, SET_COMMAND);
        member(G2, PC1, SET_COMMAND);
        member(G1, ETHERNET0, SET_COMMAND);
        ASSERT_EQ(chipMembers(PC1), 2u);
        EXPECT_EQ(egress(PC1), set<sai_object_id_t>({ port(ETHERNET8).m_port_id }));

        lagMember(PC1, ETHERNET12, "enabled");
        EXPECT_EQ(chipMembers(PC1), 2u);
        EXPECT_EQ(egress(PC1), set<sai_object_id_t>({ port(ETHERNET8).m_port_id, port(ETHERNET12).m_port_id }));
        EXPECT_EQ(port(PC1).m_l2mc_count, 2u);
        expectRefCounts();

        member(G1, PC1, DEL_COMMAND);
        member(G2, PC1, DEL_COMMAND);
        EXPECT_EQ(pendingL2mcMembers(), 0u);
        EXPECT_EQ(chipMembers(PC1), 0u);
        EXPECT_EQ(port(PC1).m_l2mc_count, 0u);
        EXPECT_FALSE(gL2mcOrch->m_syncdL2mcEntries[VLAN_1000].count(L2mcGroupKey(VLAN_1000, IpAddress("0.0.0.0"), IpAddress(G2))));
        expectRefCounts();
        expectEntriesInChip();
    }

    /* A member's link drops: teamd stops distributing on it, and the LAG's
     * group members leave its port. Taken off the LAG entirely after that,
     * and back, the members follow too. */
    TEST_F(L2mcOrchTest, LagLosesADistributingMember)
    {
        lagUp(true);
        mrouter(PC1, SET_COMMAND);
        member(G1, ETHERNET0, SET_COMMAND); /* PortChannel1 joins G1 as a router port */
        member(G1, PC1, SET_COMMAND);
        ASSERT_EQ(egress(PC1).size(), 2u);

        lagMember(PC1, ETHERNET12, "disabled");
        EXPECT_EQ(egress(PC1), set<sai_object_id_t>({ port(ETHERNET8).m_port_id }));
        lagMember(PC1, ETHERNET12, "");
        lagMember(PC1, ETHERNET12, "enabled");
        EXPECT_EQ(egress(PC1).size(), 2u);
        EXPECT_EQ(port(PC1).m_l2mc_count, 1u);
        expectRefCounts();

        member(G1, PC1, DEL_COMMAND);
        mrouter(PC1, DEL_COMMAND);
        member(G1, ETHERNET0, DEL_COMMAND);
        EXPECT_EQ(pendingL2mcMembers(), 0u);
        EXPECT_EQ(chipMembers(PC1), 0u);
        EXPECT_EQ(port(PC1).m_l2mc_count, 0u);
        EXPECT_TRUE(gL2mcOrch->m_syncdL2mcEntries[VLAN_1000].empty());
        expectEntriesInChip();
    }

    /* A member the SAI refuses when its group's last group member leaves
     * (here a router port's member whose LAG changed behind the orch, as on
     * the DX010 before this fix): the entry stays in the chip with its record,
     * instead of a record of an entry the chip no longer has. */
    TEST_F(L2mcOrchTest, RefusedMemberLeavesTheEntryWhole)
    {
        lagUp(false);
        mrouter(PC1, SET_COMMAND);
        member(G1, ETHERNET0, SET_COMMAND);
        ASSERT_EQ(chipMembers(PC1), 1u);
        for (auto &m : g_lag_members)
            m.second.egress_disabled = false; /* Ethernet12 distributes; the orch was not told */

        member(G1, ETHERNET0, DEL_COMMAND);
        EXPECT_EQ(chipMembers(ETHERNET0), 0u);
        EXPECT_TRUE(gL2mcOrch->m_syncdL2mcEntries[VLAN_1000].count(L2mcGroupKey(VLAN_1000, IpAddress("0.0.0.0"), IpAddress(G1))));
        expectEntriesInChip();
        expectRefCounts();
    }
}
