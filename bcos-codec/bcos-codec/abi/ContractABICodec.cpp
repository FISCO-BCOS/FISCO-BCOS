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
 * @brief Contract ABI serialize and deserialize tool.
 * @author: octopuswang
 * @date: 2019-04-01
 */

#include "ContractABICodec.h"

using namespace std;
using namespace bcos;
using namespace bcos::codec::abi;

const int ContractABICodec::MAX_BYTE_LENGTH;

ContractABICodec::ContractABICodec(const bcos::crypto::Hash& hashImpl) : m_hashImpl(hashImpl) {}

size_t ContractABICodec::getOffset()
{
    return offset;
}

void ContractABICodec::validOffset(std::size_t _offset)
{
    if (_offset >= data.size())
    {
        std::stringstream ss;
        ss << " deserialize failed, invalid offset , offset is " << _offset << " , length is "
           << data.size() << " , data is " << toHex(data);

        throw std::length_error(ss.str().c_str());
    }
}

void ContractABICodec::validRange(std::size_t _offset, std::size_t _length)
{
    if (_offset > data.size() || _length > data.size() - _offset)
    {
        validOffset(data.size());
    }
}

std::size_t ContractABICodec::resolveDynamicOffset(std::size_t _baseOffset, u256 const& _relOffset)
{
    if (_baseOffset > data.size() || _relOffset > u256(data.size() - _baseOffset))
    {
        validOffset(data.size());
    }
    return _baseOffset + static_cast<std::size_t>(_relOffset);
}

void ContractABICodec::abiInAux()
{
    return;
}

void ContractABICodec::abiOutAux()
{
    return;
}

bool ContractABICodec::abiOutByFuncSelector(
    bytesConstRef _data, const std::vector<std::string>& _allTypes, std::vector<std::string>& _out)
{
    data = _data;
    offset = 0;

    for (const std::string& type : _allTypes)
    {
        if ("int" == type || "int256" == type)
        {
            s256 s;
            deserialize(s, offset);
            _out.push_back(toString(s));
        }
        else if ("uint" == type || "uint256" == type)
        {
            u256 u;
            deserialize(u, offset);
            _out.push_back(toString(u));
        }
        else if ("address" == type)
        {
            Address addr;
            deserialize(addr, offset);
            _out.push_back(addr.hex());
        }
        else if ("string" == type)
        {
            u256 stringOffset;
            deserialize(stringOffset, offset);

            std::string str;
            deserialize(str, resolveDynamicOffset(0, stringOffset));
            _out.push_back(str);
        }
        else
        {  // unsupport type
            return false;
        }

        offset += MAX_BYTE_LENGTH;
    }

    return true;
}

// unsigned integer type uint256.
bytes ContractABICodec::serialise(const u256& _in)
{
    return h256(_in).asBytes();
}

// two’s complement signed integer type int256.
bytes ContractABICodec::serialise(const s256& _in)
{
    return h256(_in.convert_to<u256>()).asBytes();
}

// equivalent to uint8 restricted to the values 0 and 1. For computing the function selector,
// bool is used
bytes ContractABICodec::serialise(const bool& _in)
{
    return h256(u256(_in ? 1 : 0)).asBytes();
}

// equivalent to uint160, except for the assumed interpretation and language typing. For
// computing the function selector, address is used.
// bool is used.
bytes ContractABICodec::serialise(const Address& _in)
{
    return bytes(12, 0) + _in.asBytes();
}

// binary type of 32 bytes
bytes ContractABICodec::serialise(const string32& _in)
{
    bytes ret(32, 0);
    bytesConstRef((byte const*)_in.data(), 32).populate(bytesRef(&ret));
    return ret;
}

bytes ContractABICodec::serialise(bytesConstRef input)
{
    bytes ret;
    ret = h256(u256(input.size())).asBytes();
    ret.resize(ret.size() + (input.size() + 31) / MAX_BYTE_LENGTH * MAX_BYTE_LENGTH);
    input.populate(bytesRef(&ret).getCroppedData(32));
    return ret;
}

bytes ContractABICodec::serialise(const bytes& _in)
{
    return serialise(bytesConstRef(&_in));
}

// dynamic sized unicode string assumed to be UTF-8 encoded.
bytes ContractABICodec::serialise(const std::string& _in)
{
    bytes ret;
    ret = h256(u256(_in.size())).asBytes();
    ret.resize(ret.size() + (_in.size() + 31) / MAX_BYTE_LENGTH * MAX_BYTE_LENGTH);
    bytesConstRef(&_in).populate(bytesRef(&ret).getCroppedData(32));
    return ret;
}

bytes ContractABICodec::serialise(std::string_view _in)
{
    bytes ret;
    ret = h256(u256(_in.size())).asBytes();
    ret.resize(ret.size() + (_in.size() + 31) / MAX_BYTE_LENGTH * MAX_BYTE_LENGTH);
    bytesConstRef(reinterpret_cast<const byte*>(_in.data()), _in.size())
        .populate(bytesRef(&ret).getCroppedData(32));
    return ret;
}

void ContractABICodec::deserialize(s256& out, std::size_t _offset)
{
    validRange(_offset, MAX_BYTE_LENGTH);

    u256 u = fromBigEndian<u256>(data.getCroppedData(_offset, MAX_BYTE_LENGTH));
    if (u > u256("0x8fffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff"))
    {
        auto r =
            (bcos::u256("0xffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff") - u) +
            1;
        out = s256("-" + r.str());
    }
    else
    {
        out = u.convert_to<s256>();
    }
}

void ContractABICodec::deserialize(u256& _out, std::size_t _offset)
{
    validRange(_offset, MAX_BYTE_LENGTH);

    _out = fromBigEndian<u256>(data.getCroppedData(_offset, MAX_BYTE_LENGTH));
}

void ContractABICodec::deserialize(bool& _out, std::size_t _offset)
{
    validRange(_offset, MAX_BYTE_LENGTH);

    u256 ret = fromBigEndian<u256>(data.getCroppedData(_offset, MAX_BYTE_LENGTH));
    _out = ret > 0 ? true : false;
}

void ContractABICodec::deserialize(Address& _out, std::size_t _offset)
{
    validRange(_offset, MAX_BYTE_LENGTH);

    data.getCroppedData(_offset + MAX_BYTE_LENGTH - 20, 20).populate(_out.ref());
}

void ContractABICodec::deserialize(string32& _out, std::size_t _offset)
{
    validRange(_offset, MAX_BYTE_LENGTH);

    data.getCroppedData(_offset, MAX_BYTE_LENGTH)
        .populate(bytesRef((byte*)_out.data(), MAX_BYTE_LENGTH));
}

void ContractABICodec::deserialize(std::string& _out, std::size_t _offset)
{
    validRange(_offset, MAX_BYTE_LENGTH);

    u256 len = fromBigEndian<u256>(data.getCroppedData(_offset, MAX_BYTE_LENGTH));
    const std::size_t payloadStart = _offset + MAX_BYTE_LENGTH;
    const std::size_t remaining = data.size() - payloadStart;
    if (len > u256(remaining))
    {
        validOffset(data.size());
    }
    auto result = data.getCroppedData(payloadStart, static_cast<size_t>(len));
    _out.assign((const char*)result.data(), result.size());
}

void ContractABICodec::deserialize(bytes& _out, std::size_t _offset)
{
    validRange(_offset, MAX_BYTE_LENGTH);

    u256 len = fromBigEndian<u256>(data.getCroppedData(_offset, MAX_BYTE_LENGTH));
    const std::size_t payloadStart = _offset + MAX_BYTE_LENGTH;
    const std::size_t remaining = data.size() - payloadStart;
    if (len > u256(remaining))
    {
        validOffset(data.size());
    }
    _out = data.getCroppedData(payloadStart, static_cast<size_t>(len)).toBytes();
}