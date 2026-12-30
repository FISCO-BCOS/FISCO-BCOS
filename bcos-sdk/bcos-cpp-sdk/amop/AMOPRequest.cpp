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
 * @file AMOPRequest.cpp
 * @author: octopus
 * @date 2021-09-06
 */
#include <bcos-cpp-sdk/amop/AMOPRequest.h>
#include <boost/asio/detail/socket_ops.hpp>
#include <boost/endian/conversion.hpp>

using namespace bcos;
using namespace bcos::protocol;
using namespace bcos;

const std::size_t AMOPRequest::TOPIC_MAX_LENGTH;
const std::size_t AMOPRequest::MESSAGE_MIN_LENGTH;

bool AMOPRequest::encode(bytes& _buffer)
{
    if (m_topic.size() > TOPIC_MAX_LENGTH)
    {
        return false;
    }
    // the version
    auto version = boost::asio::detail::socket_ops::host_to_network_long(m_version);
    auto versionLen = sizeof(m_version) / sizeof(uint8_t);
    _buffer.insert(_buffer.end(), (byte*)&version, (byte*)&version + versionLen);
    // the topic length
    uint16_t length =
        boost::asio::detail::socket_ops::host_to_network_short((uint16_t)m_topic.size());
    _buffer.insert(_buffer.end(), (byte*)&length, (byte*)&length + 2);
    // the topic data
    _buffer.insert(_buffer.end(), m_topic.begin(), m_topic.end());
    // the data
    _buffer.insert(_buffer.end(), m_data.begin(), m_data.end());
    return true;
}

int64_t AMOPRequest::decode(bcos::bytesConstRef _data)
{
    if (_data.size() < MESSAGE_MIN_LENGTH)
    {
        return -1;
    }

    const auto topicLen = boost::endian::load_big_u16(_data.data() + sizeof(uint32_t));
    if (topicLen > _data.size() - MESSAGE_MIN_LENGTH)
    {
        return -1;
    }

    m_version = boost::endian::load_big_u32(_data.data());
    const auto* topic = _data.data() + MESSAGE_MIN_LENGTH;
    m_topic.assign(topic, topic + topicLen);
    m_data = _data.getCroppedData(MESSAGE_MIN_LENGTH + topicLen);
    return static_cast<int64_t>(_data.size());
}
