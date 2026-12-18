#include "TSU_Priority_OutOfOrder.h"
#include "Host_Interface_Defs.h"

namespace SSD_Components
{

TSU_Priority_OutOfOrder::TSU_Priority_OutOfOrder(const sim_object_id_type &id,
                                                 FTL *ftl,
                                                 NVM_PHY_ONFI_NVDDR2 *NVMController,
                                                 unsigned int ChannelCount,
                                                 unsigned int ChipNoPerChannel,
                                                 unsigned int DieNoPerChip,
                                                 unsigned int PlaneNoPerDie,
                                                 sim_time_type WriteReasonableSuspensionTimeForRead,
                                                 sim_time_type EraseReasonableSuspensionTimeForRead,
                                                 sim_time_type EraseReasonableSuspensionTimeForWrite,
                                                 bool EraseSuspensionEnabled,
                                                 bool ProgramSuspensionEnabled)
    : TSU_Base(id,
               ftl,
               NVMController,
               Flash_Scheduling_Type::PRIORITY_OUT_OF_ORDER,
               ChannelCount,
               ChipNoPerChannel,
               DieNoPerChip,
               PlaneNoPerDie,
               WriteReasonableSuspensionTimeForRead,
               EraseReasonableSuspensionTimeForRead,
               EraseReasonableSuspensionTimeForWrite,
               EraseSuspensionEnabled,
               ProgramSuspensionEnabled)
{
    UserReadTRQueue = new Flash_Transaction_Queue **[channel_count];
    UserWriteTRQueue = new Flash_Transaction_Queue **[channel_count];
    GCReadTRQueue = new Flash_Transaction_Queue *[channel_count];
    GCWriteTRQueue = new Flash_Transaction_Queue *[channel_count];
    GCEraseTRQueue = new Flash_Transaction_Queue *[channel_count];
    MappingReadTRQueue = new Flash_Transaction_Queue *[channel_count];
    MappingWriteTRQueue = new Flash_Transaction_Queue *[channel_count];
    nextPriorityClassRead = new IO_Flow_Priority_Class::Priority *[channel_count];
    nextPriorityClassWrite = new IO_Flow_Priority_Class::Priority * [channel_count];
    currentWeightRead = new int* [channel_count];
    currentWeightWrite = new int *[channel_count];
    for (unsigned int channelID = 0; channelID < channel_count; channelID++)
    {
        UserReadTRQueue[channelID] = new Flash_Transaction_Queue *[chip_no_per_channel];
        UserWriteTRQueue[channelID] = new Flash_Transaction_Queue *[chip_no_per_channel];
        GCReadTRQueue[channelID] = new Flash_Transaction_Queue[chip_no_per_channel];
        GCWriteTRQueue[channelID] = new Flash_Transaction_Queue[chip_no_per_channel];
        GCEraseTRQueue[channelID] = new Flash_Transaction_Queue[chip_no_per_channel];
        MappingReadTRQueue[channelID] = new Flash_Transaction_Queue[chip_no_per_channel];
        MappingWriteTRQueue[channelID] = new Flash_Transaction_Queue[chip_no_per_channel];
        nextPriorityClassRead[channelID] = new IO_Flow_Priority_Class::Priority[chip_no_per_channel];
        nextPriorityClassWrite[channelID] = new IO_Flow_Priority_Class::Priority[chip_no_per_channel];
        currentWeightRead[channelID] = new int[chip_no_per_channel];
        currentWeightWrite[channelID] = new int[chip_no_per_channel];
        for (unsigned int chipId = 0; chipId < chip_no_per_channel; chipId++)
        {
            UserReadTRQueue[channelID][chipId] = new Flash_Transaction_Queue[IO_Flow_Priority_Class::NUMBER_OF_PRIORITY_LEVELS];
            UserWriteTRQueue[channelID][chipId] = new Flash_Transaction_Queue[IO_Flow_Priority_Class::NUMBER_OF_PRIORITY_LEVELS];
            nextPriorityClassRead[channelID][chipId] = IO_Flow_Priority_Class::URGENT;
            nextPriorityClassWrite[channelID][chipId] = IO_Flow_Priority_Class::URGENT;
            currentWeightRead[channelID][chipId] = IO_Flow_Priority_Class::get_scheduling_weight(IO_Flow_Priority_Class::HIGH);
            currentWeightWrite[channelID][chipId] = IO_Flow_Priority_Class::get_scheduling_weight(IO_Flow_Priority_Class::HIGH);
            for (unsigned int priorityClass = 0; priorityClass < IO_Flow_Priority_Class::NUMBER_OF_PRIORITY_LEVELS; priorityClass++)
            {
                UserReadTRQueue[channelID][chipId][priorityClass].Set_id("User_Read_TR_Queue@" + std::to_string(channelID) + "@" + std::to_string(chipId) + "@" + IO_Flow_Priority_Class::to_string(priorityClass));
                UserWriteTRQueue[channelID][chipId][priorityClass].Set_id("User_Write_TR_Queue@" + std::to_string(channelID) + "@" + std::to_string(chipId) + "@" + IO_Flow_Priority_Class::to_string(priorityClass));
            }

            GCReadTRQueue[channelID][chipId].Set_id("GC_Read_TR_Queue@" + std::to_string(channelID) + "@" + std::to_string(chipId));
            MappingReadTRQueue[channelID][chipId].Set_id("Mapping_Read_TR_Queue@" + std::to_string(channelID) + "@" + std::to_string(chipId));
            MappingWriteTRQueue[channelID][chipId].Set_id("Mapping_Write_TR_Queue@" + std::to_string(channelID) + "@" + std::to_string(chipId));
            GCWriteTRQueue[channelID][chipId].Set_id("GC_Write_TR_Queue@" + std::to_string(channelID) + "@" + std::to_string(chipId));
            GCEraseTRQueue[channelID][chipId].Set_id("GC_Erase_TR_Queue@" + std::to_string(channelID) + "@" + std::to_string(chipId));
        }
    }
}

TSU_Priority_OutOfOrder::~TSU_Priority_OutOfOrder()
{
    for (unsigned int channelID = 0; channelID < channel_count; channelID++)
    {
        for (unsigned int chipId = 0; chipId < chip_no_per_channel; chipId++)
        {
            delete[] UserReadTRQueue[channelID][chipId];
            delete[] UserWriteTRQueue[channelID][chipId];
        }
        delete[] nextPriorityClassRead[channelID];
        delete[] nextPriorityClassWrite[channelID];
        delete[] currentWeightRead[channelID];
        delete[] currentWeightWrite[channelID];
        delete[] GCReadTRQueue[channelID];
        delete[] GCWriteTRQueue[channelID];
        delete[] GCEraseTRQueue[channelID];
        delete[] MappingReadTRQueue[channelID];
        delete[] MappingWriteTRQueue[channelID];
    }
    delete[] UserReadTRQueue;
    delete[] UserWriteTRQueue;
    delete[] nextPriorityClassRead;
    delete[] nextPriorityClassWrite;
    delete[] currentWeightRead;
    delete[] currentWeightWrite;
    delete[] GCReadTRQueue;
    delete[] GCWriteTRQueue;
    delete[] GCEraseTRQueue;
    delete[] MappingReadTRQueue;
    delete[] MappingWriteTRQueue;
}


unsigned  int TSU_Priority_OutOfOrder::get_load(NVM::FlashMemory::Physical_Page_Address page_address){

    Flash_Block_Manager_Base* fmb= ftl->BlockManager;
    unsigned int sum=0;
    sum=sum+Stats::IO_Traffic_Array_Die[page_address.ChannelID][page_address.ChipID][page_address.DieID];

    NVM::FlashMemory::Physical_Page_Address current_plane_address(page_address.ChannelID, page_address.ChipID, page_address.DieID, page_address.PlaneID, 0, 0);				
    SSD_Components::PlaneBookKeepingType* current_plane_record = fmb->Get_plane_bookkeeping_entry(current_plane_address);

    NVM::FlashMemory::Flash_Chip *chip = _NVMController->Get_chip(page_address.ChannelID, page_address.ChipID);
    // ChipStatus cs = _NVMController->GetChipStatus(chip);
    // if(cs == ChipStatus::ERASING){
    //     sum=sum+300;
    // }
    return sum;
}

 int TSU_Priority_OutOfOrder::get_erase(NVM::FlashMemory::Physical_Page_Address page_address,int j){
       
    Flash_Block_Manager_Base* fmb= ftl->BlockManager;
    int step=channel_count/Stats::Setcount;
    int shift=page_address.ChannelID/step;
    int channelid=page_address.ChannelID+(j-shift)*step;


    NVM::FlashMemory::Physical_Page_Address current_plane_address(channelid, page_address.ChipID, page_address.DieID, page_address.PlaneID, 0, 0);
                    
    SSD_Components::PlaneBookKeepingType* current_plane_record = fmb->Get_plane_bookkeeping_entry(current_plane_address);

    unsigned int current_plane_erase_count= fmb->Get_Max_Erase_count_on_plane(current_plane_address);
    
    return current_plane_erase_count; 
 }



unsigned int TSU_Priority_OutOfOrder::get_write_transaction_wait( NVM::FlashMemory::Physical_Page_Address page_address){
    unsigned int start_load=get_load(page_address);
    return start_load;
  }

void TSU_Priority_OutOfOrder::Start_simulation()
{
}

void TSU_Priority_OutOfOrder::Validate_simulation_config()
{
}

void TSU_Priority_OutOfOrder::Execute_simulator_event(MQSimEngine::Sim_Event *event)
{
}

void TSU_Priority_OutOfOrder::Report_results_in_XML(std::string name_prefix, Utils::XmlWriter &xmlwriter)
{
    name_prefix = name_prefix + ".TSU";
    xmlwriter.Write_open_tag(name_prefix);

    TSU_Base::Report_results_in_XML(name_prefix, xmlwriter);
    if (slacker_enabled) {
        xmlwriter.Write_open_tag("Slacker_WL");
        xmlwriter.Write_attribute_string("Reads", std::to_string(slack_reads));
        xmlwriter.Write_attribute_string("Writes", std::to_string(slack_writes));
        xmlwriter.Write_attribute_string("Positive_Slack", std::to_string(slack_positive));
        xmlwriter.Write_attribute_string("Read_Bypasses", std::to_string(read_bypasses));
        xmlwriter.Write_attribute_string("Write_Bypasses", std::to_string(write_bypasses));
        xmlwriter.Write_attribute_string("Spent_ns", std::to_string(slack_spent));
        xmlwriter.Write_close_tag();
    }

    for (unsigned int channelID = 0; channelID < channel_count; channelID++)
    {
        for (unsigned int chip_cntr = 0; chip_cntr < chip_no_per_channel; chip_cntr++)
        {
            for (unsigned int priorityClass = 0; priorityClass < IO_Flow_Priority_Class::NUMBER_OF_PRIORITY_LEVELS; priorityClass++)
            {   //IF = 1
                UserReadTRQueue[channelID][chip_cntr][priorityClass].Report_results_in_XML(name_prefix + ".User_Read_TR_Queue.Priority." + IO_Flow_Priority_Class::to_string(priorityClass), xmlwriter);
            }
        }
    }

    for (unsigned int channelID = 0; channelID < channel_count; channelID++)
    {
        for (unsigned int chip_cntr = 0; chip_cntr < chip_no_per_channel; chip_cntr++)
        {
            for (unsigned int priorityClass = 0; priorityClass < IO_Flow_Priority_Class::NUMBER_OF_PRIORITY_LEVELS; priorityClass++)
            {
                UserWriteTRQueue[channelID][chip_cntr][priorityClass].Report_results_in_XML(name_prefix + ".User_Write_TR_Queue.Priority." + IO_Flow_Priority_Class::to_string(priorityClass), xmlwriter);
            }
        }
    }

    for (unsigned int channelID = 0; channelID < channel_count; channelID++)
    {
        for (unsigned int chip_cntr = 0; chip_cntr < chip_no_per_channel; chip_cntr++)
        {
            MappingReadTRQueue[channelID][chip_cntr].Report_results_in_XML(name_prefix + ".Mapping_Read_TR_Queue", xmlwriter);
        }
    }

    for (unsigned int channelID = 0; channelID < channel_count; channelID++)
    {
        for (unsigned int chip_cntr = 0; chip_cntr < chip_no_per_channel; chip_cntr++)
        {
            MappingWriteTRQueue[channelID][chip_cntr].Report_results_in_XML(name_prefix + ".Mapping_Write_TR_Queue", xmlwriter);
        }
    }

    for (unsigned int channelID = 0; channelID < channel_count; channelID++)
    {
        for (unsigned int chip_cntr = 0; chip_cntr < chip_no_per_channel; chip_cntr++)
        {
            GCReadTRQueue[channelID][chip_cntr].Report_results_in_XML(name_prefix + ".GC_Read_TR_Queue", xmlwriter);
        }
    }

    for (unsigned int channelID = 0; channelID < channel_count; channelID++)
    {
        for (unsigned int chip_cntr = 0; chip_cntr < chip_no_per_channel; chip_cntr++)
        {
            GCWriteTRQueue[channelID][chip_cntr].Report_results_in_XML(name_prefix + ".GC_Write_TR_Queue", xmlwriter);
        }
    }

    for (unsigned int channelID = 0; channelID < channel_count; channelID++)
    {
        for (unsigned int chip_cntr = 0; chip_cntr < chip_no_per_channel; chip_cntr++)
        {
            GCEraseTRQueue[channelID][chip_cntr].Report_results_in_XML(name_prefix + ".GC_Erase_TR_Queue", xmlwriter);
        }
    }

    xmlwriter.Write_close_tag();
}

/**/bool TSU_Priority_OutOfOrder::Is_safe_for_evict(NVM::FlashMemory::Physical_Page_Address plane_address) {
   
}

/**/int TSU_Priority_OutOfOrder::Get_IO_Traffic_on_Plane(NVM::FlashMemory::Physical_Page_Address plane_address) {

}

/**/int TSU_Priority_OutOfOrder::Get_IO_Traffic_on_Chip(NVM::FlashMemory::Physical_Page_Address plane_address) {

}

/**/int TSU_Priority_OutOfOrder::Get_Average_IO_Traffic_on_Plane(){
    
}

/*NEW*/bool TSU_Priority_OutOfOrder::Is_IO_Traffic_on_Plane_Satis(NVM::FlashMemory::Physical_Page_Address plane_address) {
       
}

/*NEW*/void TSU_Priority_OutOfOrder::Get_IO_Traffic_Plane() {
    
}


/*NEW*/void TSU_Priority_OutOfOrder::Clear_IO_Traffic() {
    
}

void TSU_Priority_OutOfOrder::Schedule()
{
    opened_scheduling_reqs--;
    if (opened_scheduling_reqs > 0)
    {
        return;
    }

    if (opened_scheduling_reqs < 0)
    {
        PRINT_ERROR("TSU_Priority_OutOfOrder: Illegal status!");
    }

    if (transaction_receive_slots.size() == 0)
    {
        return;
    }

    for (std::list<NVM_Transaction_Flash *>::iterator it = transaction_receive_slots.begin();
         it != transaction_receive_slots.end();
         it++)
    {
        if ((*it)->Source == Transaction_Source_Type::HSAP_REWRITE)
        {
            hsap_rewrites.push_back(*it);
            continue;
        }
        switch ((*it)->Type)
        {
        case Transaction_Type::READ:
            switch ((*it)->Source)
            {
            case Transaction_Source_Type::CACHE:
            case Transaction_Source_Type::USERIO:
                if ((*it)->Priority_class != IO_Flow_Priority_Class::UNDEFINED)
                {
                    UserReadTRQueue[(*it)->Address.ChannelID][(*it)->Address.ChipID][static_cast<int>((*it)->Priority_class)].push_back((*it));

                    Stats::IO_Traffic_Array_Die[(*it)->Address.ChannelID][(*it)->Address.ChipID][(*it)->Address.DieID] = Stats::IO_Traffic_Array_Die[(*it)->Address.ChannelID][(*it)->Address.ChipID][(*it)->Address.DieID] + 1;


                    // Stats::IO_Traffic_Array_Chip[(*it)->Address.ChannelID][(*it)->Address.ChipID] = Stats::IO_Traffic_Array_Chip[(*it)->Address.ChannelID][(*it)->Address.ChipID] + 1;
                    Stats::IO_Traffic_Array[(*it)->Address.ChannelID][(*it)->Address.ChipID][(*it)->Address.DieID][(*it)->Address.PlaneID] = Stats::IO_Traffic_Array[(*it)->Address.ChannelID][(*it)->Address.ChipID][(*it)->Address.DieID][(*it)->Address.PlaneID] + 1;
                    // Stats::IO_Traffic_Array_Total = Stats::IO_Traffic_Array_Total + 1;
                }
                else
                {
                    UserReadTRQueue[(*it)->Address.ChannelID][(*it)->Address.ChipID][IO_Flow_Priority_Class::HIGH].push_back((*it));

                    Stats::IO_Traffic_Array_Die[(*it)->Address.ChannelID][(*it)->Address.ChipID][(*it)->Address.DieID] = Stats::IO_Traffic_Array_Die[(*it)->Address.ChannelID][(*it)->Address.ChipID][(*it)->Address.DieID] + 1;

                    // Stats::IO_Traffic_Array_Chip[(*it)->Address.ChannelID][(*it)->Address.ChipID] = Stats::IO_Traffic_Array_Chip[(*it)->Address.ChannelID][(*it)->Address.ChipID] + 1;
                    Stats::IO_Traffic_Array[(*it)->Address.ChannelID][(*it)->Address.ChipID][(*it)->Address.DieID][(*it)->Address.PlaneID] = Stats::IO_Traffic_Array[(*it)->Address.ChannelID][(*it)->Address.ChipID][(*it)->Address.DieID][(*it)->Address.PlaneID] + 1;
                    // Stats::IO_Traffic_Array_Total = Stats::IO_Traffic_Array_Total + 1;
                }
                break;
            case Transaction_Source_Type::MAPPING:
                MappingReadTRQueue[(*it)->Address.ChannelID][(*it)->Address.ChipID].push_back((*it));

                Stats::IO_Traffic_Array_Die[(*it)->Address.ChannelID][(*it)->Address.ChipID][(*it)->Address.DieID] = Stats::IO_Traffic_Array_Die[(*it)->Address.ChannelID][(*it)->Address.ChipID][(*it)->Address.DieID] + 1;


                // Stats::IO_Traffic_Array_Chip[(*it)->Address.ChannelID][(*it)->Address.ChipID] = Stats::IO_Traffic_Array_Chip[(*it)->Address.ChannelID][(*it)->Address.ChipID] + 1;
                Stats::IO_Traffic_Array[(*it)->Address.ChannelID][(*it)->Address.ChipID][(*it)->Address.DieID][(*it)->Address.PlaneID] = Stats::IO_Traffic_Array[(*it)->Address.ChannelID][(*it)->Address.ChipID][(*it)->Address.DieID][(*it)->Address.PlaneID] + 1;
                // Stats::IO_Traffic_Array_Total = Stats::IO_Traffic_Array_Total + 1;
                break;
            case Transaction_Source_Type::GC_WL:
                GCReadTRQueue[(*it)->Address.ChannelID][(*it)->Address.ChipID].push_back((*it));

                Stats::IO_Traffic_Array_Die[(*it)->Address.ChannelID][(*it)->Address.ChipID][(*it)->Address.DieID] = Stats::IO_Traffic_Array_Die[(*it)->Address.ChannelID][(*it)->Address.ChipID][(*it)->Address.DieID] + 11;


                // Stats::IO_Traffic_Array_Chip[(*it)->Address.ChannelID][(*it)->Address.ChipID] = Stats::IO_Traffic_Array_Chip[(*it)->Address.ChannelID][(*it)->Address.ChipID] + 1;
                Stats::IO_Traffic_Array[(*it)->Address.ChannelID][(*it)->Address.ChipID][(*it)->Address.DieID][(*it)->Address.PlaneID] = Stats::IO_Traffic_Array[(*it)->Address.ChannelID][(*it)->Address.ChipID][(*it)->Address.DieID][(*it)->Address.PlaneID] + 1;
                // Stats::IO_Traffic_Array_Total = Stats::IO_Traffic_Array_Total + 1;
                break;
            default:
                PRINT_ERROR("TSU_OutOfOrder: unknown source type for a read transaction!")
            }
            break;
        case Transaction_Type::WRITE:
            switch ((*it)->Source)
            {
            case Transaction_Source_Type::CACHE:
            case Transaction_Source_Type::USERIO:
                if ((*it)->Priority_class != IO_Flow_Priority_Class::UNDEFINED)
                {
                    UserWriteTRQueue[(*it)->Address.ChannelID][(*it)->Address.ChipID][static_cast<int>((*it)->Priority_class)].push_back((*it));

                    Stats::IO_Traffic_Array_Die[(*it)->Address.ChannelID][(*it)->Address.ChipID][(*it)->Address.DieID] = Stats::IO_Traffic_Array_Die[(*it)->Address.ChannelID][(*it)->Address.ChipID][(*it)->Address.DieID] + 10;



                    // Stats::IO_Traffic_Array_Chip[(*it)->Address.ChannelID][(*it)->Address.ChipID] = Stats::IO_Traffic_Array_Chip[(*it)->Address.ChannelID][(*it)->Address.ChipID] + 10;
                    Stats::IO_Traffic_Array[(*it)->Address.ChannelID][(*it)->Address.ChipID][(*it)->Address.DieID][(*it)->Address.PlaneID] = Stats::IO_Traffic_Array[(*it)->Address.ChannelID][(*it)->Address.ChipID][(*it)->Address.DieID][(*it)->Address.PlaneID] + 10;
                    // Stats::IO_Traffic_Array_Total = Stats::IO_Traffic_Array_Total + 10;
                }
                else
                {
                    UserWriteTRQueue[(*it)->Address.ChannelID][(*it)->Address.ChipID][IO_Flow_Priority_Class::HIGH].push_back((*it));

                    Stats::IO_Traffic_Array_Die[(*it)->Address.ChannelID][(*it)->Address.ChipID][(*it)->Address.DieID] = Stats::IO_Traffic_Array_Die[(*it)->Address.ChannelID][(*it)->Address.ChipID][(*it)->Address.DieID] + 10;

                    // Stats::IO_Traffic_Array_Chip[(*it)->Address.ChannelID][(*it)->Address.ChipID] = Stats::IO_Traffic_Array_Chip[(*it)->Address.ChannelID][(*it)->Address.ChipID] + 10;
                    Stats::IO_Traffic_Array[(*it)->Address.ChannelID][(*it)->Address.ChipID][(*it)->Address.DieID][(*it)->Address.PlaneID] = Stats::IO_Traffic_Array[(*it)->Address.ChannelID][(*it)->Address.ChipID][(*it)->Address.DieID][(*it)->Address.PlaneID] + 10;
                    // Stats::IO_Traffic_Array_Total = Stats::IO_Traffic_Array_Total + 10;
                }
                break;
            case Transaction_Source_Type::MAPPING:
                MappingWriteTRQueue[(*it)->Address.ChannelID][(*it)->Address.ChipID].push_back((*it));

                 Stats::IO_Traffic_Array_Die[(*it)->Address.ChannelID][(*it)->Address.ChipID][(*it)->Address.DieID] = Stats::IO_Traffic_Array_Die[(*it)->Address.ChannelID][(*it)->Address.ChipID][(*it)->Address.DieID] + 10;
                 
                // Stats::IO_Traffic_Array_Chip[(*it)->Address.ChannelID][(*it)->Address.ChipID] = Stats::IO_Traffic_Array_Chip[(*it)->Address.ChannelID][(*it)->Address.ChipID] + 10;
                Stats::IO_Traffic_Array[(*it)->Address.ChannelID][(*it)->Address.ChipID][(*it)->Address.DieID][(*it)->Address.PlaneID] = Stats::IO_Traffic_Array[(*it)->Address.ChannelID][(*it)->Address.ChipID][(*it)->Address.DieID][(*it)->Address.PlaneID] + 10;
                // Stats::IO_Traffic_Array_Total = Stats::IO_Traffic_Array_Total + 10;
                break;
            case Transaction_Source_Type::GC_WL:
                GCWriteTRQueue[(*it)->Address.ChannelID][(*it)->Address.ChipID].push_back((*it));

                // Stats::IO_Traffic_Array_Die[(*it)->Address.ChannelID][(*it)->Address.ChipID][(*it)->Address.DieID] = Stats::IO_Traffic_Array_Die[(*it)->Address.ChannelID][(*it)->Address.ChipID][(*it)->Address.DieID] + 10;


                // Stats::IO_Traffic_Array_Chip[(*it)->Address.ChannelID][(*it)->Address.ChipID] = Stats::IO_Traffic_Array_Chip[(*it)->Address.ChannelID][(*it)->Address.ChipID] + 10;
                Stats::IO_Traffic_Array[(*it)->Address.ChannelID][(*it)->Address.ChipID][(*it)->Address.DieID][(*it)->Address.PlaneID] = Stats::IO_Traffic_Array[(*it)->Address.ChannelID][(*it)->Address.ChipID][(*it)->Address.DieID][(*it)->Address.PlaneID] + 10;
                // Stats::IO_Traffic_Array_Total = Stats::IO_Traffic_Array_Total + 10;
                break;
            default:
                PRINT_ERROR("TSU_OutOfOrder: unknown source type for a write transaction!")
            }
            break;
        case Transaction_Type::ERASE:
            GCEraseTRQueue[(*it)->Address.ChannelID][(*it)->Address.ChipID].push_back((*it));
            for(int i=0;i<die_no_per_chip;i++){
                Stats::IO_Traffic_Array_Die[(*it)->Address.ChannelID][(*it)->Address.ChipID][i] = Stats::IO_Traffic_Array_Die[(*it)->Address.ChannelID][(*it)->Address.ChipID][i] + 50;
            }
            break;
        default:
            break;
        }
    }

    if (slacker_enabled) schedule_slacker_batch();

    for (flash_channel_ID_type channelID = 0; channelID < channel_count; channelID++)
    {
        if (_NVMController->Get_channel_status(channelID) == BusChannelStatus::IDLE)
        {
            handle_channel_idle_signal(channelID);
        }
    }
}

Flash_Transaction_Queue *TSU_Priority_OutOfOrder::get_next_read_service_queue(NVM::FlashMemory::Flash_Chip *chip)
{
    if (UserReadTRQueue[chip->ChannelID][chip->ChipID][IO_Flow_Priority_Class::URGENT].size() > 0)
    {
        return &UserReadTRQueue[chip->ChannelID][chip->ChipID][IO_Flow_Priority_Class::URGENT];
    }

    int numberOfTries = 0;
    while(numberOfTries < IO_Flow_Priority_Class::get_scheduling_weight(IO_Flow_Priority_Class::HIGH))
    {
        nextPriorityClassRead[chip->ChannelID][chip->ChipID] = IO_Flow_Priority_Class::to_priority((nextPriorityClassRead[chip->ChannelID][chip->ChipID] + 1) % IO_Flow_Priority_Class::NUMBER_OF_PRIORITY_LEVELS);
        if (nextPriorityClassRead[chip->ChannelID][chip->ChipID] == IO_Flow_Priority_Class::URGENT)
        {
            nextPriorityClassRead[chip->ChannelID][chip->ChipID] = IO_Flow_Priority_Class::HIGH;
        }
        if (nextPriorityClassRead[chip->ChannelID][chip->ChipID] == IO_Flow_Priority_Class::HIGH)
        {
            numberOfTries++;
            currentWeightRead[chip->ChannelID][chip->ChipID]--;
            if (currentWeightRead[chip->ChannelID][chip->ChipID] <= 0)
            {
                currentWeightRead[chip->ChannelID][chip->ChipID] = IO_Flow_Priority_Class::get_scheduling_weight(IO_Flow_Priority_Class::HIGH);
            }
        }
        if (IO_Flow_Priority_Class::get_scheduling_weight(nextPriorityClassRead[chip->ChannelID][chip->ChipID]) >= currentWeightRead[chip->ChannelID][chip->ChipID]
            && UserReadTRQueue[chip->ChannelID][chip->ChipID][nextPriorityClassRead[chip->ChannelID][chip->ChipID]].size() > 0)
        {
            return &UserReadTRQueue[chip->ChannelID][chip->ChipID][nextPriorityClassRead[chip->ChannelID][chip->ChipID]];
        }
    }

    return NULL;
}

bool TSU_Priority_OutOfOrder::service_read_transaction(NVM::FlashMemory::Flash_Chip *chip)
{
    Flash_Transaction_Queue *sourceQueue1 = NULL, *sourceQueue2 = NULL;

    //Flash transactions that are related to FTL mapping data have the highest priority
    if (MappingReadTRQueue[chip->ChannelID][chip->ChipID].size() > 0)
    {
        sourceQueue1 = &MappingReadTRQueue[chip->ChannelID][chip->ChipID];
        if (ftl->GC_and_WL_Unit->GC_is_in_urgent_mode(chip) && GCReadTRQueue[chip->ChannelID][chip->ChipID].size() > 0)
        {
            sourceQueue2 = &GCReadTRQueue[chip->ChannelID][chip->ChipID];
        }
        else
        {
            sourceQueue2 = get_next_read_service_queue(chip);
        }
    }
    else if (ftl->GC_and_WL_Unit->GC_is_in_urgent_mode(chip))
    {
        //If flash transactions related to GC are prioritzed (non-preemptive execution mode of GC), then GC queues are checked first
        if (GCReadTRQueue[chip->ChannelID][chip->ChipID].size() > 0)
        {
            sourceQueue1 = &GCReadTRQueue[chip->ChannelID][chip->ChipID];
            sourceQueue2 = get_next_read_service_queue(chip);
        }
        else if (GCWriteTRQueue[chip->ChannelID][chip->ChipID].size() > 0)
        {
            return false;
        }
        else if (GCEraseTRQueue[chip->ChannelID][chip->ChipID].size() > 0)
        {
            return false;
        }
        else
        {
            sourceQueue1 = get_next_read_service_queue(chip);
            if (sourceQueue1 == NULL)
            {
                return false;
            }
        }
    }
    else
    {
        //If GC is currently executed in the preemptive mode, then user IO transaction queues are checked first
        sourceQueue1 = get_next_read_service_queue(chip);
        if (sourceQueue1 != NULL)
        {
            if (GCReadTRQueue[chip->ChannelID][chip->ChipID].size() > 0)
            {
                sourceQueue2 = &GCReadTRQueue[chip->ChannelID][chip->ChipID];
            }
        }
        else if (get_next_write_service_queue(chip) != NULL)
        {
            return false;
        }
        else if (GCReadTRQueue[chip->ChannelID][chip->ChipID].size() > 0)
        {
            sourceQueue1 = &GCReadTRQueue[chip->ChannelID][chip->ChipID];
        }
        else
        {
            return false;
        }
    }

    bool suspensionRequired = false;
    ChipStatus cs = _NVMController->GetChipStatus(chip);
    switch (cs)
    {
    case ChipStatus::IDLE:
        break;
    case ChipStatus::WRITING:
        /**//*if (_NVMController->CheckSuspendLock(chip)) {
            return false;
        }*/

        if (!programSuspensionEnabled || _NVMController->HasSuspendedCommand(chip))
        {
            return false;
        }
        if (_NVMController->Expected_finish_time(chip) - Simulator->Time() < writeReasonableSuspensionTimeForRead)
        {
            return false;
        }
        suspensionRequired = true;
        /**///break;

    case ChipStatus::ERASING:
        /**//*if (_NVMController->CheckSuspendLock(chip)) {
            return false;
        }*/

        if (!eraseSuspensionEnabled || _NVMController->HasSuspendedCommand(chip))
        {
            return false;
        }
        if (_NVMController->Expected_finish_time(chip) - Simulator->Time() < eraseReasonableSuspensionTimeForRead)
        {
            return false;
        }
        suspensionRequired = true;
        /**///break;

    default:
        return false;
    }

    issue_command_to_chip(sourceQueue1, sourceQueue2, Transaction_Type::READ, suspensionRequired);

    return true;
}

Flash_Transaction_Queue *TSU_Priority_OutOfOrder::get_next_write_service_queue(NVM::FlashMemory::Flash_Chip *chip)
{
    if (UserWriteTRQueue[chip->ChannelID][chip->ChipID][IO_Flow_Priority_Class::URGENT].size() > 0)
    {
        return &UserWriteTRQueue[chip->ChannelID][chip->ChipID][IO_Flow_Priority_Class::URGENT];
    }

    int numberOfTries = 0;
    while (numberOfTries < IO_Flow_Priority_Class::get_scheduling_weight(IO_Flow_Priority_Class::HIGH))
    {
        nextPriorityClassWrite[chip->ChannelID][chip->ChipID] = IO_Flow_Priority_Class::to_priority((nextPriorityClassWrite[chip->ChannelID][chip->ChipID] + 1) % IO_Flow_Priority_Class::NUMBER_OF_PRIORITY_LEVELS);
        if (nextPriorityClassWrite[chip->ChannelID][chip->ChipID] == IO_Flow_Priority_Class::URGENT)
        {
            nextPriorityClassWrite[chip->ChannelID][chip->ChipID] = IO_Flow_Priority_Class::HIGH;
        }
        if (nextPriorityClassWrite[chip->ChannelID][chip->ChipID] == IO_Flow_Priority_Class::HIGH)
        {
            numberOfTries++;
            currentWeightWrite[chip->ChannelID][chip->ChipID]--;
            if (currentWeightWrite[chip->ChannelID][chip->ChipID] <= 0)
            {
                currentWeightWrite[chip->ChannelID][chip->ChipID] = IO_Flow_Priority_Class::get_scheduling_weight(IO_Flow_Priority_Class::HIGH);
            }
        }
        if (IO_Flow_Priority_Class::get_scheduling_weight(nextPriorityClassWrite[chip->ChannelID][chip->ChipID]) >= currentWeightWrite[chip->ChannelID][chip->ChipID]
            && UserWriteTRQueue[chip->ChannelID][chip->ChipID][nextPriorityClassWrite[chip->ChannelID][chip->ChipID]].size() > 0)
        {
            return &UserWriteTRQueue[chip->ChannelID][chip->ChipID][nextPriorityClassWrite[chip->ChannelID][chip->ChipID]];
        }
    }

    return NULL;
}

bool TSU_Priority_OutOfOrder::service_write_transaction(NVM::FlashMemory::Flash_Chip *chip)
{
    Flash_Transaction_Queue *sourceQueue1 = NULL, *sourceQueue2 = NULL;
    //Flash transactions that are related to FTL mapping data have the highest priority
    if (MappingWriteTRQueue[chip->ChannelID][chip->ChipID].size() > 0)
    {
        sourceQueue1 = &MappingWriteTRQueue[chip->ChannelID][chip->ChipID];
        if (ftl->GC_and_WL_Unit->GC_is_in_urgent_mode(chip) && GCWriteTRQueue[chip->ChannelID][chip->ChipID].size() > 0)
        {
            sourceQueue2 = &GCWriteTRQueue[chip->ChannelID][chip->ChipID];
        }
        else
        {
            sourceQueue2 = get_next_write_service_queue(chip);
        }
    }
    //If flash transactions related to GC are prioritzed (non-preemptive execution mode of GC), then GC queues are checked first
    else if (ftl->GC_and_WL_Unit->GC_is_in_urgent_mode(chip))
    {
        if (GCWriteTRQueue[chip->ChannelID][chip->ChipID].size() > 0)
        {
            sourceQueue1 = &GCWriteTRQueue[chip->ChannelID][chip->ChipID];
            sourceQueue2 = get_next_write_service_queue(chip);        
        }
        else if (GCEraseTRQueue[chip->ChannelID][chip->ChipID].size() > 0)
        {
            return false;
        }
        else
        {
            sourceQueue1 = get_next_write_service_queue(chip);
            if(sourceQueue1 == NULL)
            {
                return false;
            }
        }   
    }
    else
    {
        //If GC is currently executed in the preemptive mode, then user IO transaction queues are checked first
        sourceQueue1 = get_next_write_service_queue(chip);
        if (sourceQueue1 != NULL)
        {
            if (GCWriteTRQueue[chip->ChannelID][chip->ChipID].size() > 0)
            {
                sourceQueue2 = &GCWriteTRQueue[chip->ChannelID][chip->ChipID];
            }
        }
        else if (GCWriteTRQueue[chip->ChannelID][chip->ChipID].size() > 0)
        {
            sourceQueue1 = &GCWriteTRQueue[chip->ChannelID][chip->ChipID];
        }
        else
        {
            return false;
        }
    }

    bool suspensionRequired = false;
    ChipStatus cs = _NVMController->GetChipStatus(chip);
    switch (cs)
    {
    case ChipStatus::IDLE:
        break;
    case ChipStatus::ERASING:
        if (!eraseSuspensionEnabled || _NVMController->HasSuspendedCommand(chip))
            return false;
        if (_NVMController->Expected_finish_time(chip) - Simulator->Time() < eraseReasonableSuspensionTimeForWrite)
            return false;
        suspensionRequired = true;
    default:
        return false;
    }

    const bool issued = issue_command_to_chip(sourceQueue1, sourceQueue2, Transaction_Type::WRITE, suspensionRequired);

    return !Get_hsap() || issued;
}

bool TSU_Priority_OutOfOrder::service_erase_transaction(NVM::FlashMemory::Flash_Chip *chip)
{
    if (_NVMController->GetChipStatus(chip) != ChipStatus::IDLE)
    {
        return false;
    }

    Flash_Transaction_Queue *source_queue = &GCEraseTRQueue[chip->ChannelID][chip->ChipID];
    if (source_queue->size() == 0)
    {
        return false;
    }

    issue_command_to_chip(source_queue, NULL, Transaction_Type::ERASE, false);

    return true;
}
} // namespace SSD_Components
