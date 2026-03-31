#include "fstream.h"
#include <vector>
#include <cstring>
#include <iostream>

// Disk event types: normal, failed, replaced
enum class EventType {
  NORMAL,  // Normal: all disks working
  FAILED,  // Failed: specified disk has failed (file deleted)
  REPLACED // Replaced: specified disk has been replaced (file cleared)
};

class RAID5Controller {
private:
  std::vector<sjtu::fstream *> drives_; // fstream objects for disk files
  int blocks_per_drive_;               // Number of blocks per disk
  int block_size_;                     // Size of each block
  int num_disks_;                      // Number of disks
  int failed_drive_;                   // Failed disk ID, -1 means no failure

  // Calculate which disk stores the parity block for group i
  int get_parity_disk(int group) {
    return (num_disks_ - 1 - group % num_disks_);
  }

  // Map logical block ID to physical disk and block position
  void map_block(int block_id, int &disk, int &local_block) {
    int group = block_id / (num_disks_ - 1);
    int offset_in_group = block_id % (num_disks_ - 1);

    local_block = group;
    int parity_disk = get_parity_disk(group);

    // In this group, skip the parity disk, place data blocks on other disks
    if (offset_in_group < parity_disk) {
      disk = offset_in_group;
    } else {
      disk = offset_in_group + 1;
    }
  }

  // Read a block from physical disk
  void read_physical_block(int disk, int local_block, char *result) {
    drives_[disk]->seekg(local_block * block_size_, std::ios::beg);
    drives_[disk]->read(result, block_size_);
  }

  // Write a block to physical disk
  void write_physical_block(int disk, int local_block, const char *data) {
    drives_[disk]->seekp(local_block * block_size_, std::ios::beg);
    drives_[disk]->write(data, block_size_);
    drives_[disk]->flush();
  }

public:
  RAID5Controller(std::vector<sjtu::fstream *> drives, int blocks_per_drive,
                  int block_size = 4096) {
    drives_ = drives;
    blocks_per_drive_ = blocks_per_drive;
    block_size_ = block_size;
    num_disks_ = drives.size();
    failed_drive_ = -1;
  }

  void Start(EventType event_type_, int drive_id) {
    if (event_type_ == EventType::NORMAL) {
      failed_drive_ = -1;
    } else if (event_type_ == EventType::FAILED) {
      failed_drive_ = drive_id;
    } else if (event_type_ == EventType::REPLACED) {
      // Need to rebuild data on the replaced disk
      std::vector<char> buffer(block_size_);
      std::vector<char> temp(block_size_);

      for (int local_block = 0; local_block < blocks_per_drive_; local_block++) {
        int group = local_block;
        int parity_disk = get_parity_disk(group);

        // Calculate what should be stored in this block (data or parity)
        if (drive_id == parity_disk) {
          // This position should be a parity block, recalculate it
          std::memset(buffer.data(), 0, block_size_);
          for (int d = 0; d < num_disks_; d++) {
            if (d != drive_id) {
              read_physical_block(d, local_block, temp.data());
              for (int i = 0; i < block_size_; i++) {
                buffer[i] ^= temp[i];
              }
            }
          }
          write_physical_block(drive_id, local_block, buffer.data());
        } else {
          // This position should be a data block, recover from other disks
          std::memset(buffer.data(), 0, block_size_);
          for (int d = 0; d < num_disks_; d++) {
            if (d != drive_id) {
              read_physical_block(d, local_block, temp.data());
              for (int i = 0; i < block_size_; i++) {
                buffer[i] ^= temp[i];
              }
            }
          }
          write_physical_block(drive_id, local_block, buffer.data());
        }
      }

      // After replacement, system returns to normal
      failed_drive_ = -1;
    }
  }

  void Shutdown() {
    for (auto drive : drives_) {
      if (drive && drive->is_open()) {
        drive->close();
      }
    }
  }

  void ReadBlock(int block_id, char *result) {
    int disk, local_block;
    map_block(block_id, disk, local_block);

    if (failed_drive_ == -1 || failed_drive_ != disk) {
      // Normal mode or degraded mode but data block is not on failed disk
      read_physical_block(disk, local_block, result);
      // Clear any EOF flags after reading
      if (!drives_[disk]->good() && drives_[disk]->eof()) {
        drives_[disk]->clear();
      }
    } else {
      // Degraded mode and data block is on failed disk, recover from other disks
      int group = local_block;  // group is same as local_block
      int parity_disk = get_parity_disk(group);

      std::vector<char> temp(block_size_);
      std::memset(result, 0, block_size_);

      for (int d = 0; d < num_disks_; d++) {
        if (d != failed_drive_) {
          read_physical_block(d, local_block, temp.data());
          for (int i = 0; i < block_size_; i++) {
            result[i] ^= temp[i];
          }
        }
      }
    }
  }

  void WriteBlock(int block_id, const char *data) {
    int disk, local_block;
    map_block(block_id, disk, local_block);

    int group = block_id / (num_disks_ - 1);
    int parity_disk = get_parity_disk(group);

    if (failed_drive_ == -1) {
      // Normal mode
      // Read old data and old parity block
      std::vector<char> old_data(block_size_);
      std::vector<char> old_parity(block_size_);

      read_physical_block(disk, local_block, old_data.data());
      read_physical_block(parity_disk, local_block, old_parity.data());

      // Calculate new parity block
      std::vector<char> new_parity(block_size_);
      for (int i = 0; i < block_size_; i++) {
        new_parity[i] = old_parity[i] ^ old_data[i] ^ data[i];
      }

      // Write new data and new parity block
      write_physical_block(disk, local_block, data);
      write_physical_block(parity_disk, local_block, new_parity.data());
    } else {
      // Degraded mode
      if (failed_drive_ == disk) {
        // Data block is on failed disk, only update parity block
        if (failed_drive_ != parity_disk) {
          // Recalculate parity block
          std::vector<char> new_parity(block_size_);
          std::memset(new_parity.data(), 0, block_size_);

          std::vector<char> temp(block_size_);
          for (int d = 0; d < num_disks_; d++) {
            if (d == failed_drive_) {
              // Use new data
              for (int i = 0; i < block_size_; i++) {
                new_parity[i] ^= data[i];
              }
            } else if (d != parity_disk) {
              read_physical_block(d, local_block, temp.data());
              for (int i = 0; i < block_size_; i++) {
                new_parity[i] ^= temp[i];
              }
            }
          }
          write_physical_block(parity_disk, local_block, new_parity.data());
        }
      } else if (failed_drive_ == parity_disk) {
        // Parity block is on failed disk, only write data block
        write_physical_block(disk, local_block, data);
      } else {
        // Both data and parity blocks are not on failed disk
        std::vector<char> old_data(block_size_);
        std::vector<char> old_parity(block_size_);

        read_physical_block(disk, local_block, old_data.data());
        read_physical_block(parity_disk, local_block, old_parity.data());

        std::vector<char> new_parity(block_size_);
        for (int i = 0; i < block_size_; i++) {
          new_parity[i] = old_parity[i] ^ old_data[i] ^ data[i];
        }

        write_physical_block(disk, local_block, data);
        write_physical_block(parity_disk, local_block, new_parity.data());
      }
    }
  }

  int Capacity() {
    return (num_disks_ - 1) * blocks_per_drive_;
  }
};
