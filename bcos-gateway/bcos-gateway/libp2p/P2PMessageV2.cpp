/*
 *  Copyright (C) 2021 FISCO BCOS.
 *  SPDX-License-Identifier: Apache-2.0
 *  Licensed under the Apache License, Version 2.0 (the "License");
 *  you may not use this file except in compliance with the License.
 *  You may obtain a copy of the License at
 *
 *   http://www.apache.org/licenses/LICENSE-2.0
 *
 *  Unless required by applicable law or agreed to in writing, software
 *  distributed under the License is distributed on an "AS IS" BASIS,
 *  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 *  See the License for the specific language governing permissions and
 *  limitations under the License.
 *
 * @file P2PMessageV2.cpp
 * @brief: extend srcNodeID and dstNodeID for message forward
 * @author: yujiechen
 * @date 2021-05-04
 */

#include "P2PMessageV2.h"
#include "Common.h"
using namespace bcos;
using namespace bcos::gateway;

bool P2PMessageV2::encodeHeaderImpl(bytes& _buffer) const
{
    auto ret = P2PMessage::encodeHeaderImpl(_buffer);
    if (m_version <= (uint16_t)(bcos::protocol::ProtocolVersion::V0))
    {
        return ret;
    }
    if (m_srcP2PNodeID.size() > P2PMessageOptions::MAX_NODEID_LENGTH)
    {
        P2PMSG_LOG(ERROR) << LOG_DESC("srcP2PNodeID length valid")
                          << LOG_KV("srcP2PNodeID length", m_srcP2PNodeID.size());
        return false;
    }
    if (m_dstP2PNodeID.size() > P2PMessageOptions::MAX_NODEID_LENGTH)
    {
        P2PMSG_LOG(ERROR) << LOG_DESC("dstP2PNodeID length valid")
                          << LOG_KV("dstP2PNodeID length", m_dstP2PNodeID.size());
        return false;
    }
    // ecode ttl
    auto ttlData = boost::asio::detail::socket_ops::host_to_network_short(m_ttl);
    _buffer.insert(_buffer.end(), (byte*)&ttlData, (byte*)&ttlData + 2);

    // encode srcP2PNodeID
    auto srcP2PNodeIDLen =
        boost::asio::detail::socket_ops::host_to_network_short(m_srcP2PNodeID.size());
    _buffer.insert(_buffer.end(), (byte*)&srcP2PNodeIDLen, (byte*)&srcP2PNodeIDLen + 2);
    _buffer.insert(_buffer.end(), m_srcP2PNodeID.begin(), m_srcP2PNodeID.end());

    // encode dstP2PNodeID
    auto dstP2PNodeIDLen =
        boost::asio::detail::socket_ops::host_to_network_short(m_dstP2PNodeID.size());
    _buffer.insert(_buffer.end(), (byte*)&dstP2PNodeIDLen, (byte*)&dstP2PNodeIDLen + 2);
    _buffer.insert(_buffer.end(), m_dstP2PNodeID.begin(), m_dstP2PNodeID.end());
    return true;
}

int32_t P2PMessageV2::decodeHeader(const bytesConstRef& _buffer)
{
    int32_t offset = P2PMessage::decodeHeader(_buffer);
    // FIB-66: propagate error from base decodeHeader
    if (offset < 0)
    {
        return offset;
    }
    if (m_version <= bcos::protocol::ProtocolVersion::V0)
    {
        return offset;
    }

    // The packet was not fully received by the network.
    if (_buffer.size() < m_length)
    {
        return MessageDecodeStatus::MESSAGE_INCOMPLETE;
    }

    // Only the current frame belongs to this header. Variable-length IDs can make
    // the following integer unaligned, so read its two bytes in network order.
    auto readUint16 = [&](uint16_t& value) {
        if (static_cast<uint32_t>(offset) + 2 > m_length)
        {
            return false;
        }
        value = static_cast<uint16_t>((_buffer[offset] << 8) | _buffer[offset + 1]);
        offset += 2;
        return true;
    };
    auto readNodeID = [&](std::string& id) {
        uint16_t size = 0;
        if (!readUint16(size) || static_cast<uint32_t>(offset) + size > m_length)
        {
            return false;
        }
        id.assign(reinterpret_cast<char const*>(_buffer.data() + offset), size);
        offset += size;
        return true;
    };

    uint16_t ttl = 0;
    if (!readUint16(ttl) || !readNodeID(m_srcP2PNodeID) || !readNodeID(m_dstP2PNodeID))
    {
        return MessageDecodeStatus::MESSAGE_ERROR;
    }
    m_ttl = static_cast<int16_t>(ttl);
    return offset;
}
int16_t bcos::gateway::P2PMessageV2::ttl() const
{
    return m_ttl;
}
void bcos::gateway::P2PMessageV2::setTTL(int16_t _ttl)
{
    m_ttl = _ttl;
}
bcos::gateway::Message::Ptr bcos::gateway::P2PMessageFactoryV2::buildMessage()
{
    auto message = std::make_shared<P2PMessageV2>();
    return message;
}
