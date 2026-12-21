/*
 * Key-value database
 *
 * Bojan Jurca with Copilot and Gemini, 2026
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 * keyValueDatabase.hpp for Arduino (ESP boards with flash disk)
 */

#ifndef __KEY_VALUE_DATABASE_HPP__
    #define __KEY_VALUE_DATABASE_HPP__

    // ----- TUNNING PARAMETERS -----

    #define __KEY_VALUE_DATABASE_PCT_FREE__ 0.2 // how much space is left free in data block to let data "breed" a little - only makes sense for String values 

    // ----- CODE -----
    
    #include <map.h>
    #include <vector.h>
    #include <FS.h>
    #include <threadSafeFS.h>

    // error flags
    #define err_data_changed    ((signed char) 0b10010000) // -112 - unexpected data value found
    #define err_file_io         ((signed char) 0b10100000) //  -96 - file operation error
    #define err_cant_do_it_now  ((signed char) 0b11000000) //  -64 - for example changing the data while iterating or loading the data if already loaded

    static SemaphoreHandle_t __keyValueDatabaseSemaphore__ = xSemaphoreCreateMutex (); 

    struct freeBlockType {
        uint32_t blockOffset;
        int16_t blockSize;

        #ifdef __OSTREAM_H__
            friend lstd::ostream& operator << (lstd::ostream& os, freeBlockType& fbt) {
                return os << "{offset:" << fbt.blockOffset << ", size:" << fbt.blockSize << "}";
            }
        #endif
    };


    template <class keyType, class valueType> class keyValueDatabase : private lstd::map<keyType, uint32_t> {
        
        friend class Proxy;

        private:

            signed char __errorFlags__ = 0;
            threadSafeFS::FS& __fileSystem__;

            mutable valueType __dummyValue1__ = {};
            mutable valueType __dummyValue2__ = {};

            template <bool IsTrivial = lstd::is_trivially_copyable<valueType>::value>
            typename lstd::enable_if<IsTrivial, valueType&>::type
            __reset_dummy__ () const {
                __dummyValue1__ = __dummyValue2__;
                return __dummyValue1__;
            }

            template <bool IsTrivial = lstd::is_trivially_copyable<valueType>::value>
            typename lstd::enable_if<!IsTrivial, valueType&>::type
            __reset_dummy__ () const {
                __dummyValue1__.valueType::~valueType();
                new (&__dummyValue1__) valueType(__dummyValue2__);
                return __dummyValue1__;
            }

        public:

            signed char errorFlags () const { return __errorFlags__ & 0b01111111; }
            void clearErrorFlags () { __errorFlags__ = 0; }

            keyValueDatabase (threadSafeFS::FS& fileSystem) : __fileSystem__ (fileSystem) {}
            #if TSFS_FS_COUNT == 1
                keyValueDatabase () : __fileSystem__ (tsfs) {}
            #endif

            ~keyValueDatabase () { 
                Close ();
            } 

           /*
            *  Loads the data from data file.
            */
            signed char Open (const char *dataFileName) {
                Lock ();
                if (__dataFile__) {
                    __errorFlags__ |= err_cant_do_it_now;
                    Unlock (); 
                    return err_cant_do_it_now;
                }

                __dataFile__ = __fileSystem__.open (dataFileName, "r+");
                if (!__dataFile__) {
                    __dataFile__ = __fileSystem__.open (dataFileName, "w");
                    if (__dataFile__) {
                        __dataFile__.close (); 
                        __dataFile__ = __fileSystem__.open (dataFileName, "r+");
                    } else {
                        __errorFlags__ |= err_file_io;
                        Unlock ();
                        return err_file_io;
                    }
                }

                if (__dataFile__.isDirectory ()) {
                    __dataFile__.close ();
                    __errorFlags__ |= err_file_io;
                    Unlock (); 
                    return err_file_io;
                }

                __dataFileSize__ = __dataFile__.size ();         
                uint64_t blockOffset = 0;

                while (blockOffset < __dataFileSize__ && blockOffset < 0xFFFFFFFF) {
                    int16_t blockSize;
                    keyType key;
                    valueType value;

                    signed char e = __readBlock__ (blockSize, key, value, (uint32_t) blockOffset, true);
                    if (e) {
                        __dataFile__.close ();
                        Unlock (); 
                        return e;
                    }

                    if (blockSize > 0) {
                        lstd::map<keyType, uint32_t>::clearErrorFlags ();
                        auto r = lstd::map<keyType, uint32_t>::emplace (key, (uint32_t) blockOffset);
                        if (!r.second) {
                            __dataFile__.close ();
                            __errorFlags__ |= lstd::map<keyType, uint32_t>::errorFlags ();
                            Unlock (); 
                            return lstd::map<keyType, uint32_t>::errorFlags ();
                        }
                    } else {
                        blockSize = (int16_t) -blockSize;
                        signed char e = __freeBlocksList__.push_back ( {(uint32_t) blockOffset, blockSize} );
                        if (e) {
                            __dataFile__.close ();
                            __errorFlags__ |= __freeBlocksList__.errorFlags ();
                            Unlock (); 
                            return e;
                        }
                    } 

                    blockOffset += blockSize;
                }

                Unlock (); 
                return err_ok;
            }

            void Close () {
                if (__dataFile__) {
                    __dataFile__.close ();
                }
            }

            bool Opened () const {
                return __dataFile__;
            }

            unsigned long dataFileSize () const { return __dataFileSize__; } 

            int size () const { return lstd::map<keyType, uint32_t>::size (); }

           /*
            *  Inserts a new key-value pair.
            */
            signed char Insert (const keyType& key, const valueType& value) {
                if (!__dataFile__) { 
                    __errorFlags__ |= err_file_io;
                    return err_file_io; 
                }

                if (!lstd::__is_valid__ (key) || !lstd::__is_valid__ (value)) {
                    __errorFlags__ |= err_bad_alloc;
                    return err_bad_alloc;
                }

                Lock (); 
                if (__inIteration__) {
                    __errorFlags__ |= err_cant_do_it_now;
                    Unlock (); 
                    return err_cant_do_it_now;
                }

                size_t dataSize = sizeof (int16_t);
                size_t blockSize = dataSize;
                if constexpr (lstd::is_same<keyType, String>::value) {
                    dataSize += (key.length () + 1);
                    blockSize += (key.length () + 1) + 0.5 + (key.length () + 1) * __KEY_VALUE_DATABASE_PCT_FREE__;
                } else {
                    dataSize += sizeof (keyType);
                    blockSize += sizeof (keyType);
                }                
                if constexpr (lstd::is_same<valueType, String>::value) {
                    dataSize += (value.length () + 1);
                    blockSize += (value.length () + 1) + 0.5 + (value.length () + 1) * __KEY_VALUE_DATABASE_PCT_FREE__;
                } else {
                    dataSize += sizeof (valueType);
                    blockSize += sizeof (valueType);
                }
                if (blockSize > 32768) {
                    __errorFlags__ |= err_bad_alloc;
                    Unlock (); 
                    return err_bad_alloc;
                }

                int freeBlockIndex = -1;
                uint32_t minWaste = 0xFFFFFFFF;
                for (int i = 0; i < __freeBlocksList__.size (); i ++) {
                    if (__freeBlocksList__ [i].blockSize >= dataSize && __freeBlocksList__ [i].blockSize - dataSize < minWaste) {
                        freeBlockIndex = i;
                        minWaste = __freeBlocksList__ [i].blockSize - dataSize;
                    }
                }

                uint32_t blockOffset;                
                if (freeBlockIndex == -1) {
                    blockOffset = __dataFileSize__;
                } else {
                    blockOffset = __freeBlocksList__ [freeBlockIndex].blockOffset;
                    blockSize = __freeBlocksList__ [freeBlockIndex].blockSize;
                }

                lstd::map<keyType, uint32_t>::clearErrorFlags ();
                auto r = lstd::map<keyType, uint32_t>::emplace (key, (uint32_t) blockOffset);
                if (!r.second) {
                    __errorFlags__ |= lstd::map<keyType, uint32_t>::errorFlags ();
                    Unlock (); 
                    return lstd::map<keyType, uint32_t>::errorFlags ();
                }

                byte *block = (byte *) malloc (blockSize);
                if (!block) {
                    if (lstd::map<keyType, uint32_t>::erase (key) == 0) {
                        __dataFile__.close ();
                        __errorFlags__ |= lstd::map<keyType, uint32_t>::errorFlags();
                        Unlock (); 
                        return err_bad_alloc;
                    }
                    __errorFlags__ |= err_bad_alloc;
                    Unlock (); 
                    return err_bad_alloc;
                }

                int16_t i = 0;
                int16_t bs = (int16_t) blockSize;
                memcpy (block + i, &bs, sizeof (bs)); i += sizeof (bs);
                if constexpr (lstd::is_same<keyType, String>::value) {
                    size_t l = key.length () + 1;
                    memcpy (block + i, key.c_str (), l); i += l;
                } else {
                    memcpy (block + i, &key, sizeof (key)); i += sizeof (key);
                }       
                if constexpr (lstd::is_same<valueType, String>::value) {
                    size_t l = value.length () + 1;
                    memcpy (block + i, value.c_str (), l); i += l;
                } else {
                    memcpy (block + i, &value, sizeof (value)); i += sizeof (value);
                }

                signed char e = __writeAndFlush__ (block, blockSize, blockOffset);
                if (e != err_ok) {
                    free (block);
                    bs = -bs;
                    if (__writeAndFlush__ ((byte *) &bs, sizeof (bs), blockOffset) != err_ok) {
                        __dataFile__.close ();
                        Unlock ();
                        return err_file_io;
                    }
                    if (lstd::map<keyType, uint32_t>::erase (key) == 0) {
                        __dataFile__.close ();
                        __errorFlags__ |= lstd::map<keyType, uint32_t>::errorFlags ();
                        Unlock (); 
                        return err_file_io;
                    }
                    Unlock (); 
                    return err_file_io;
                }

                free (block);

                if (freeBlockIndex != -1)
                    __freeBlocksList__.erase (__freeBlocksList__.begin () + freeBlockIndex);
                
                Unlock (); 
                return err_ok;
            }

           /*
            *  Retrieve blockOffset from (memory) map.
            */
            signed char FindBlockOffset (const keyType& key, uint32_t& blockOffset) {
                if (!lstd::__is_valid__ (key)) {
                    __errorFlags__ |= err_bad_alloc;
                    return err_bad_alloc;
                }

                Lock ();
                lstd::map<keyType, uint32_t>::clearErrorFlags ();
                auto p = lstd::map<keyType, uint32_t>::find (key);
                if (p != nullptr) {
                    blockOffset = p->second;
                    Unlock ();  
                    return err_ok;
                } else {
                    signed char e = lstd::map<keyType, uint32_t>::errorFlags ();
                    if (e) {
                        __errorFlags__ |= e;
                        Unlock ();  
                        return e;
                    } else {
                        Unlock ();  
                        return err_not_found;                      
                    }
                }
            }

           /*
            *  Reads the value from (disk) __dataFile__.
            */
            signed char FindValue (const keyType& key, valueType *value, uint32_t blockOffset = 0xFFFFFFFF) { 
                if (!__dataFile__) {
                    __errorFlags__ |= err_file_io;
                    return err_file_io; 
                }

                if (!lstd::__is_valid__ (key)) {
                    __errorFlags__ |= err_bad_alloc;
                    return err_bad_alloc;
                }

                keyType storedKey = {};

                Lock (); 

                if (blockOffset == 0xFFFFFFFF) {
                    lstd::map<keyType, uint32_t>::clearErrorFlags ();
                    auto p = lstd::map<keyType, uint32_t>::find (key); 
                    if (!p) {
                        signed char e = lstd::map<keyType, uint32_t>::errorFlags ();
                        if (e) {
                            __errorFlags__ |= e;
                            Unlock ();  
                            return e;
                        } else {
                            Unlock ();
                            return err_not_found;
                        }
                    }
                    blockOffset = p->second;
                }

                int16_t blockSize;
                if (!__readBlock__ (blockSize, storedKey, *value, blockOffset)) {
                    if (blockSize > 0 && storedKey == key) {
                        Unlock ();  
                        return err_ok;
                    } else {
                        __errorFlags__ |= err_data_changed;
                        Unlock ();  
                        return err_data_changed;
                    }
                } else {
                    __errorFlags__ |= err_file_io;
                    Unlock ();  
                    return err_file_io; 
                } 
            }

           /*
            *  Updates the value associated with the key.
            */
            signed char Update (const keyType& key, const valueType& newValue, uint32_t *pBlockOffset = NULL) {
                bool reuseTheSameBlock = false;

                if (!__dataFile__) { 
                    __errorFlags__ |= err_file_io;
                    return err_file_io; 
                }

                if (!lstd::__is_valid__ (key) || !lstd::__is_valid__ (newValue)) {
                    __errorFlags__ |= err_bad_alloc;
                    return err_bad_alloc;
                }

                Lock (); 

                if (!pBlockOffset) {
                    lstd::map<keyType, uint32_t>::clearErrorFlags ();
                    auto p = lstd::map<keyType, uint32_t>::find (key);
                    if (!p) {
                        signed char e = lstd::map<keyType, uint32_t>::errorFlags ();
                        if (e) {
                            __errorFlags__ |= e;
                            Unlock ();  
                            return e;
                        } else {
                            __errorFlags__ |= err_not_found;
                            Unlock ();
                            return err_not_found;
                        }
                    }
                    pBlockOffset = &(p->second);
                }

                int16_t blockSize;
                size_t newBlockSize;
                keyType storedKey;
                valueType storedValue;

                signed char e = __readBlock__ (blockSize, storedKey, storedValue, *pBlockOffset, true);
                if (e) {
                    Unlock ();  
                    return err_file_io;
                } 
                
                if (blockSize <= 0 || storedKey != key) {
                    __errorFlags__ |= err_data_changed;
                    Unlock ();  
                    return err_data_changed;
                }

                size_t dataSize = sizeof (int16_t);
                newBlockSize = dataSize;
                if constexpr (lstd::is_same<keyType, String>::value) {
                    dataSize += (key.length () + 1);
                    newBlockSize += (key.length () + 1) + 0.5 + (key.length () + 1) * __KEY_VALUE_DATABASE_PCT_FREE__;
                } else {
                    dataSize += sizeof (keyType);
                    newBlockSize += sizeof (keyType);
                }                
                if constexpr (lstd::is_same<valueType, String>::value) {
                    dataSize += (newValue.length () + 1);
                    newBlockSize += (newValue.length () + 1) + 0.5 + (newValue.length () + 1) * __KEY_VALUE_DATABASE_PCT_FREE__;
                } else {
                    dataSize += sizeof (valueType);
                    newBlockSize += sizeof (valueType);
                }
                if (newBlockSize > 32768) {
                    __errorFlags__ |= err_bad_alloc;
                    Unlock ();
                    return err_bad_alloc;
                }

                if (dataSize <= blockSize) {
                    reuseTheSameBlock = true;                    
                    uint32_t dataFileOffset = *pBlockOffset + sizeof (int16_t);
                    if constexpr (lstd::is_same<keyType, String>::value) {
                        dataFileOffset += (key.length () + 1);
                    } else {
                        dataFileOffset += sizeof (keyType);
                    }                

                    int16_t bufferSize;
                    byte *pBuffer;
                    if constexpr (lstd::is_same<valueType, String>::value) {
                        bufferSize = (newValue.length () + 1);
                        pBuffer = (byte *) newValue.c_str ();
                    } else {
                        bufferSize = sizeof (newValue);
                        pBuffer = (byte *) &newValue;
                    }

                    if (__writeAndFlush__ (pBuffer, bufferSize, dataFileOffset) != err_ok) {
                        __dataFile__.close ();
                        __errorFlags__ |= err_file_io;
                        Unlock ();  
                        return err_file_io;
                    }
                } else {
                    int freeBlockIndex = -1;
                    uint32_t minWaste = 0xFFFFFFFF;
                    for (int i = 0; i < __freeBlocksList__.size (); i ++) {
                        if (__freeBlocksList__ [i].blockSize >= dataSize && __freeBlocksList__ [i].blockSize - dataSize < minWaste) {
                            freeBlockIndex = i;
                            minWaste = __freeBlocksList__ [i].blockSize - dataSize;
                        }
                    }

                    uint32_t newBlockOffset;          
                    if (freeBlockIndex == -1) {
                        newBlockOffset = __dataFileSize__;
                    } else {
                        newBlockOffset = __freeBlocksList__ [freeBlockIndex].blockOffset;
                        newBlockSize = __freeBlocksList__ [freeBlockIndex].blockSize;
                    }

                    byte *block = (byte *) malloc (newBlockSize);
                    if (!block) {
                        __errorFlags__ |= err_bad_alloc;
                        Unlock (); 
                        return err_bad_alloc;
                    }

                    int16_t i = 0;
                    int16_t bs = (int16_t) newBlockSize;
                    memcpy (block + i, &bs, sizeof (bs)); i += sizeof (bs);
                    if constexpr (lstd::is_same<keyType, String>::value) {
                        size_t l = key.length () + 1;
                        memcpy (block + i, key.c_str (), l); i += l;
                    } else {
                        memcpy (block + i, &key, sizeof (key)); i += sizeof (key);
                    }       
                    if constexpr (lstd::is_same<valueType, String>::value) {
                        size_t l = newValue.length () + 1;
                        memcpy (block + i, newValue.c_str (), l); i += l;
                    } else {
                        memcpy (block + i, &newValue, sizeof (newValue)); i += sizeof (newValue);
                    }

                    if (__writeAndFlush__ (block, dataSize, newBlockOffset) != err_ok) {
                        free (block);
                        newBlockSize = (int16_t) -newBlockSize;
                        if (__writeAndFlush__ ((byte *) &newBlockSize, sizeof (newBlockSize), newBlockOffset) != err_ok) {
                            __dataFile__.close ();
                        }
                        __errorFlags__ |= err_file_io;
                        Unlock (); 
                        return err_file_io;
                    }
                    free (block);

                    if (!reuseTheSameBlock) {
                        if (freeBlockIndex != -1) {
                            __freeBlocksList__.erase (__freeBlocksList__.begin () + freeBlockIndex);
                        }

                        blockSize = (int16_t) -blockSize;
                        if (__writeAndFlush__ ((byte *) &blockSize, sizeof (blockSize), *pBlockOffset) != err_ok) {
                            __dataFile__.close ();
                            __errorFlags__ |= err_file_io;
                            Unlock (); 
                            return err_file_io;
                        }
                    }

                    __freeBlocksList__.push_back ( {*pBlockOffset, (int16_t) -blockSize} );
                    *pBlockOffset = newBlockOffset;
                }

                Unlock ();  
                return err_ok;
            }

           /*
            *  Updates the value associated with the key through callback function.
            */
            signed char Update (const keyType& key, void (*updateCallback) (valueType &value), uint32_t *pBlockOffset = NULL) {
                if (!__dataFile__) { 
                    __errorFlags__ |= err_file_io;
                    return err_file_io; 
                }

                if (!lstd::__is_valid__ (key)) {
                    __errorFlags__ |= err_bad_alloc;
                    return err_bad_alloc;
                }

                Lock (); 

                valueType value;
                signed char e = FindValue (key, &value); 
                if (e) {
                    __errorFlags__ |= e;
                    Unlock ();  
                    return e;
                }

                updateCallback (value);

                e = Update (key, value, pBlockOffset); 
                if (e) {
                    __errorFlags__ |= e;
                    Unlock ();  
                    return e;
                }                
                Unlock ();
                return err_ok;
            }

           /*
            *  Updates or inserts key-value pair.
            */
            signed char Upsert (const keyType& key, const valueType& newValue) {
                if (!__dataFile__) { 
                    __errorFlags__ |= err_file_io;
                    return err_file_io; 
                }

                if (!lstd::__is_valid__ (key) || !lstd::__is_valid__ (newValue)) {
                    __errorFlags__ |= err_bad_alloc;
                    return err_bad_alloc;
                }

                Lock ();
                signed char e = err_ok;
                uint32_t blockOffset;
                
                // Check if key already exists
                if (FindBlockOffset (key, blockOffset) == err_ok) {
                    e = Update (key, newValue, NULL);
                } else {
                    e = Insert (key, newValue);
                }
                
                Unlock ();
                return e; 
            }

            signed char Upsert (const keyType& key, void (*updateCallback) (valueType &value), const valueType& defaultValue) {
                if (!__dataFile__) { 
                    __errorFlags__ |= err_file_io;
                    return err_file_io; 
                }

                if (!lstd::__is_valid__ (key) || !lstd::__is_valid__ (defaultValue)) {
                    __errorFlags__ |= err_bad_alloc;
                    return err_bad_alloc;
                }

                Lock (); 
                signed char e = err_ok;
                uint32_t blockOffset;
                if (FindBlockOffset (key, blockOffset) == err_ok) {
                    e = Update (key, updateCallback, &blockOffset);
                } else {
                    e = Insert (key, defaultValue);
                }
                Unlock ();
                return e; 
            }

            signed char Upsert (const keyType& key, void (*upsertCallback) (valueType &value), uint32_t *pBlockOffset = NULL) {
                if (!__dataFile__) { 
                    __errorFlags__ |= err_file_io;
                    return err_file_io; 
                }

                if (!lstd::__is_valid__ (key)) {
                    __errorFlags__ |= err_bad_alloc;
                    return err_bad_alloc;
                }

                Lock (); 

                valueType value = {};
                signed char e = FindValue (key, &value); 
                switch (e) {
                    case err_ok:
                        upsertCallback (value);
                        e = Update (key, value, pBlockOffset);
                        break;
                    case err_not_found:
                        upsertCallback (value);
                        e = Insert (key, value);
                        break;
                    default:
                        __errorFlags__ |= e;
                        Unlock ();  
                        return e;
                }
                
                if (e) {
                    __errorFlags__ |= e;
                    Unlock ();  
                    return e;
                }                
                Unlock ();
                return err_ok;
            }

           /*
            *  Deletes key-value pair.
            */
            signed char Delete (const keyType& key) {
                if (!__dataFile__) { 
                    __errorFlags__ |= err_file_io;
                    return err_file_io; 
                }

                if (!lstd::__is_valid__ (key)) {
                    __errorFlags__ |= err_bad_alloc;
                    return err_bad_alloc;
                }

                Lock (); 

                if (__inIteration__) {
                    __errorFlags__ |= err_cant_do_it_now;
                    Unlock (); 
                    return err_cant_do_it_now;
                }

                uint32_t blockOffset;
                signed char e = FindBlockOffset (key, blockOffset);
                if (e) {
                    Unlock (); 
                    return e;
                }

                if (!__dataFile__.seek (blockOffset, SeekSet)) {
                    __errorFlags__ |= err_file_io;
                    Unlock (); 
                    return err_file_io;
                }
                int16_t blockSize;
                if (__dataFile__.read ((uint8_t *) &blockSize, sizeof (blockSize)) != sizeof (blockSize)) {
                    __errorFlags__ |= err_file_io;
                    Unlock (); 
                    return err_file_io;
                }

                if (blockSize < 0) {
                    __errorFlags__ |= err_data_changed;
                    Unlock (); 
                    return err_data_changed; 
                }

                lstd::map<keyType, uint32_t>::clearErrorFlags();
                if (lstd::map<keyType, uint32_t>::erase (key) == 0) {                
                    signed char e = lstd::map<keyType, uint32_t>::errorFlags();
                    __errorFlags__ |= e;
                    Unlock (); 
                    return e;
                }

                blockSize = -blockSize;
                if (__writeAndFlush__ ((byte *) &blockSize, sizeof (blockSize), blockOffset) != err_ok) {
                    if (!lstd::map<keyType, uint32_t>::emplace (key, blockOffset).second)
                        __dataFile__.close ();
                    __errorFlags__ |= err_file_io;
                    Unlock (); 
                    return err_file_io;
                }

                blockSize = -blockSize;
                __freeBlocksList__.push_back ( {blockOffset, blockSize} );

                Unlock ();  
                return err_ok;
            }

           /*
            *  Proxy class for operator []
            */
            class Proxy {

                private:
                    keyValueDatabase *__parent__;
                    const keyType& __key__;

                public:
                    Proxy (keyValueDatabase *parent, const keyType& key) : __parent__ (parent), __key__ (key) {}

                    // Read value: value = kvp[key]
                    operator valueType () const {
                        valueType value = {};
                        if (!lstd::__is_valid__ (__key__)) {
                            __parent__->__errorFlags__ |= err_bad_alloc;
                            return value;
                        }

                        signed char e = __parent__->FindValue (__key__, &value);
                        if (e != err_ok)
                            __parent__->__errorFlags__ |= e;

                        return value;
                    }

                    // Write value: kvp[key] = value
                    Proxy& operator= (const valueType& value) {
                        if (!lstd::__is_valid__ (__key__) || !lstd::__is_valid__ (value)) {
                            __parent__->__errorFlags__ |= err_bad_alloc;
                            return *this;
                        }

                        __parent__->Upsert (__key__, value);
                        return *this;
                    }

                    // Chain assignment: kvp[key1] = kvp[key2]
                    Proxy& operator= (const Proxy& other) {
                        if (this != &other) {
                            valueType val = other;
                            *this = val;
                        }
                        return *this;
                    }

                    // Prefix ++ (for numeric data types, Strings ignore it)
                    Proxy& operator++ () {
                        if constexpr (lstd::is_arithmetic<valueType>::value) {
                            __parent__->Upsert (__key__, [](valueType& v) { ++v; });
                        }
                        return *this;
                    }

                    // Postfix ++
                    valueType operator++ (int) {
                        valueType oldValue = {};
                        if constexpr (lstd::is_arithmetic<valueType>::value) {
                            __parent__->Lock ();
                            signed char e = __parent__->FindValue (__key__, &oldValue);
                            if (e == err_not_found)
                                oldValue = 0;
                            else if (e != err_ok) {
                                __parent__->__errorFlags__ |= e;
                                __parent__->Unlock ();
                                return oldValue;
                            }
                            __parent__->Upsert (__key__, oldValue + 1);
                            __parent__->Unlock ();
                        }
                        return oldValue;
                    }

                    // Prefix --
                    Proxy& operator-- () {
                        if constexpr (lstd::is_arithmetic<valueType>::value) {
                            __parent__->Upsert (__key__, [](valueType& v) { --v; });
                        }
                        return *this;
                    }

                    // Postfix --
                    valueType operator-- (int) {
                        valueType oldValue = {};
                        if constexpr (lstd::is_arithmetic<valueType>::value) {
                            __parent__->Lock ();
                            signed char e = __parent__->FindValue (__key__, &oldValue);
                            if (e == err_not_found)
                                oldValue = 0;
                            else if (e != err_ok) {
                                __parent__->__errorFlags__ |= e;
                                __parent__->Unlock ();
                                return oldValue;
                            }
                            __parent__->Upsert (__key__, oldValue - 1);
                            __parent__->Unlock ();
                        }
                        return oldValue;
                    }
            };

            // operator [] zfor reading and writing through Proxy
            Proxy operator [] (const keyType& key) {
                return Proxy (this, key);
            }

            // const operator []
            const valueType& operator [] (const keyType& key) const {
                if (!lstd::__is_valid__ (key)) {
                    const_cast<keyValueDatabase*>(this)->__errorFlags__ |= err_bad_alloc;
                    return __reset_dummy__ ();
                }

                valueType& val = __reset_dummy__ ();
                signed char e = const_cast<keyValueDatabase*>(this)->FindValue (key, &val);
                if (e != err_ok) {
                    const_cast<keyValueDatabase*>(this)->__errorFlags__ |= e;
                    return __reset_dummy__ ();
                }

                return val;
            }

           /*
            *  Truncates key-value pairs.
            */
            signed char Truncate () {
                char dataFileName [255];
                strcpy (dataFileName, __dataFile__.path ().c_str ());

                Lock (); 
                    if (__inIteration__) {
                        __errorFlags__ |= err_cant_do_it_now;
                        Unlock (); 
                        return err_cant_do_it_now;
                    }

                    if (__dataFile__) __dataFile__.close (); 

                    __dataFile__ = __fileSystem__.open (dataFileName, "w");
                    if (__dataFile__) {
                        __dataFile__.close (); 
                    } else {
                        __errorFlags__ |= err_file_io;
                        Unlock ();  
                        return err_file_io;
                    }

                    __dataFile__ = __fileSystem__.open (dataFileName, "r+");
                    if (!__dataFile__) {
                        __errorFlags__ |= err_file_io;
                        Unlock ();  
                        return err_file_io;
                    }

                    __dataFileSize__ = 0; 
                    lstd::map<keyType, uint32_t>::clear ();
                    __freeBlocksList__.clear ();
                Unlock ();  
                return err_ok;
            }

            struct keyBlockOffsetPair {
                keyType key;
                uint32_t blockOffset;
            };        

            class iterator : public lstd::map<keyType, uint32_t>::iterator {
                public:
                    iterator (keyValueDatabase* pkvp, bool pointToFirstPair) : lstd::map<keyType, uint32_t>::iterator (pkvp, pointToFirstPair) {
                        __pkvp__ = pkvp;
                    }

                    ~iterator () {
                        if (__pkvp__) {
                            __pkvp__->__inIteration__ --;
                            __pkvp__->Unlock (); 
                        }
                    }

                    keyBlockOffsetPair& operator * () { return (keyBlockOffsetPair&) lstd::map<keyType, uint32_t>::iterator::operator *(); }
                    operator bool () const { return __pkvp__->size () > 0; }

                private:
                    keyValueDatabase* __pkvp__ = NULL;
            };

            iterator begin () {
                Lock ();
                __inIteration__ ++;
                return iterator (this, true); 
            } 

            iterator end () { 
                Lock ();
                __inIteration__ ++;
                return iterator (this, false); 
            } 

            iterator first_element () { 
                if (size () == 0)
                    return end ();
                return begin ();
            }

            iterator last_element () {
                if (size () == 0)
                    return end ();
                iterator it = end ();
                --it;
                return it;
            }

            void Lock () { 
                xSemaphoreTakeRecursive (__semaphore__, portMAX_DELAY); 
            } 

            void Unlock () { 
                xSemaphoreGiveRecursive (__semaphore__); 
            }

        private:

            threadSafeFS::File __dataFile__;
            unsigned long __dataFileSize__ = 0;

            signed char __writeAndFlush__ (byte *block, uint16_t blockSize, uint32_t blockOffset) {
                if (!__dataFile__.seek (blockOffset, SeekSet)) {
                    __errorFlags__ |= err_file_io;
                    return err_file_io;
                }

                bool appendFile = blockOffset == __dataFileSize__;
                uint32_t newExpectedFileSize = (appendFile ? __dataFileSize__ + blockSize : __dataFileSize__);

                uint32_t written = __dataFile__.write (block, blockSize);
                __dataFile__.flush ();

                if (written != blockSize || newExpectedFileSize != __dataFile__.size ()) {
                    __errorFlags__ |= err_file_io;
                    return err_file_io;
                }

                __dataFileSize__ = newExpectedFileSize;
                return err_ok;
            }

            lstd::vector<freeBlockType> __freeBlocksList__;
            SemaphoreHandle_t __semaphore__ = xSemaphoreCreateRecursiveMutex (); 
            int __inIteration__ = 0;

            signed char __readBlock__ (int16_t& blockSize, keyType& key, valueType& value, uint32_t blockOffset, bool skipReadingValue = false) {
                if (!__dataFile__.seek (blockOffset, SeekSet)) {
                    __errorFlags__ |= err_file_io;
                    return err_file_io;
                }

                if (__dataFile__.read ((uint8_t *) &blockSize, sizeof (int16_t)) != sizeof (blockSize)) {
                    __errorFlags__ |= err_file_io;
                    return err_file_io;
                }

                if (blockSize < 0) { 
                    return err_ok;
                }

                if constexpr (lstd::is_same<keyType, String>::value) {
                    while (__dataFile__.available ()) { 
                        char c = (char) __dataFile__.read (); 
                        if (!c) break;
                        if (!key.concat (c)) {
                            __errorFlags__ |= err_bad_alloc;
                            return err_bad_alloc;
                        }
                    }
                } else {
                    if (__dataFile__.read ((uint8_t *) &key, sizeof (key)) != sizeof (key)) {
                        __errorFlags__ |= err_file_io;
                        return err_file_io;
                    }                                
                }

                if (!skipReadingValue) {
                    if constexpr (lstd::is_same<valueType, String>::value) {
                        while (__dataFile__.available ()) {
                            char c = (char) __dataFile__.read ();
                            if (!c) break;
                            if (!value.concat (c)) {
                                __errorFlags__ |= err_bad_alloc;
                                return err_bad_alloc;     
                            }
                        }
                    } else {
                        if (__dataFile__.read ((uint8_t *) &value, sizeof (value)) != sizeof (value)) {
                            __errorFlags__ |= err_file_io;
                            return err_file_io;
                        }                                
                    }
                }

                return err_ok;
            }
    };

    #ifndef __FIRST_LAST_ELEMENT__
        #define __FIRST_LAST_ELEMENT__

        template <typename T>
        typename T::iterator first_element (T& obj) { return obj.first_element (); }

        template <typename T>
        typename T::iterator last_element (T& obj) { return obj.last_element (); }

    #endif

#endif