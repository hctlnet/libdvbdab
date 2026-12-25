#pragma once
/**
 * @file ehb_parser.hpp
 * @brief The programme information files of the DAB programme guide (SPI), in
 *        their binary form (ETSI TS 102 371): what the services broadcast and when
 *
 * Such a file (".EHB" with most encoders) comes in the MOT carousel of a
 * programme guide. It holds the programmes of one day, as a rule for one service.
 */

#include "mot_decoder.hpp"
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <functional>
#include <string>
#include <vector>

namespace dvbdab {

/// A programme at one time. A programme that is broadcast several times gives one for each time.
struct EpgEvent {
    std::string title;
    std::string description;
    time_t start_time = 0;
    uint32_t duration_seconds = 0;
    uint32_t event_id = 0;           ///< the shortId of the programme (24 bits)

    /// The duration of a programme that is longer than the file can express (a
    /// good 18 hours): it goes on until the next one begins
    static constexpr uint32_t OPEN_END = 86400;
};

/// The programmes a file has for one service
struct ServiceSchedule {
    uint16_t service_id = 0;
    std::string service_name;
    std::vector<EpgEvent> events;
    time_t base_date = 0;            ///< the day in the name of the file (midnight UTC); 0: there is none
    std::string language;            ///< default language of the file (ISO 639, two or three letters); empty: not said
    /// The period the file is for, 0 = not given. The file is complete for this
    /// period: whatever only an earlier file had there is cancelled.
    time_t scope_start = 0;
    time_t scope_end = 0;
};

/// Called for each service a file has programmes for
using EhbScheduleCallback = std::function<void(const ServiceSchedule& schedule)>;

class EhbParser {
public:
    /// The ensemble the files are received in (0 = not known). They may also
    /// cover services of other ensembles, which are left out.
    void setEnsemble(uint8_t ecc, uint16_t eid) { ecc_ = ecc; eid_ = eid; }

    void setScheduleCallback(EhbScheduleCallback cb) { schedule_callback_ = std::move(cb); }

    /// Reads a file with the header it was sent with. Returns false if it is
    /// not such a file or has nothing for a service of this ensemble.
    bool parse(const MOTHeaderInfo& header, const uint8_t* data, size_t len);

    /// The same for a file of which only the name is known
    bool parse(const std::string& filename, const uint8_t* data, size_t len);

    /// The last one the callback was called with
    const ServiceSchedule& getLastSchedule() const { return last_schedule_; }

private:
    uint8_t ecc_{0};
    uint16_t eid_{0};
    ServiceSchedule last_schedule_;
    EhbScheduleCallback schedule_callback_;
};

} // namespace dvbdab
