type Printer = {
    name: string
    model: string
    ip: string
    shelf: string | null
}

export const printers: Printer[] = [
    {name: "Tigress", model: "MK4",ip: "192.168.11.1", shelf: null},
    {name: "Nick", model: "MK4",ip: "192.168.11.2", shelf: null},
    {name: "Tony", model: "MK4",ip: "192.168.11.3", shelf: null},

    {name: "Nemo", model: "MK3",ip: "192.168.12.1", shelf: null},
    {name: "Pochita", model: "MK3",ip: "192.168.12.2", shelf: null},
    {name: "Charmander", model: "MK3",ip: "192.168.12.3", shelf: null},
    {name: "Lorax", model: "MK3",ip: "192.168.12.4", shelf: null},
    
    {name: "Simba", model: "CORE 1",ip: "192.168.10.1", shelf: null},
    {name: "Foxy", model: "CORE 1",ip: "192.168.10.2", shelf: null}
]